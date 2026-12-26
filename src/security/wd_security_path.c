#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_tile_packet.h"
#include "wd_security_memory.h"
#include "wd_security_path_control.h"
#include "wd_security_path_internal.h"
#include "wd_security_probe_internal.h"
#include "wd_security_rekey.h"
#include "wd_security_socket.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_path {
    struct wd_security_control* control;
    struct wd_security_rekey    tx, rx;
    struct wd_endpoint          peer;
    enum wd_security_udp_domain domain;
    int                         fd, server, token_live, registered;
    unsigned int                attempts;
    uint64_t                    next_retry, last_challenge, endpoint_drops;
    unsigned char               token[WD_SECURITY_PATH_TOKEN_BYTES];
};
static int info(const struct wd_security_path* p, struct wd_security_path_info* out) {
    if (!p)
        return -EINVAL;
    return wd_security_control_path_info(p->control, p->domain, out);
}
static int socket_port(int fd, int df, uint16_t* port) {
    if (fd < 0)
        return -EINVAL;
    struct wd_endpoint address;
    socklen_t          len = sizeof(address);
    if (getsockname(fd, (struct sockaddr*)&address, &len) < 0)
        return -errno;
    if (!wd_endpoint_valid(&address, len) || !address.sin_port)
        return -EINVAL;
    *port = ntohs(address.sin_port);
    int type;
    const bool ipv6 = address.sin_family == AF_INET6;
    len = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0)
        return -errno;
    if (type != SOCK_DGRAM)
        return -EINVAL;
    const int flags = fcntl(fd, F_GETFD);
    if (flags < 0)
        return -errno;
    if (!(flags & FD_CLOEXEC))
        return -EINVAL;
    len = sizeof(address);
    if (!getpeername(fd, (struct sockaddr*)&address, &len))
        return -EINVAL;
    if (errno != ENOTCONN)
        return -errno;
    if (df)
    {
        int mode;
        len = sizeof(mode);
        if (getsockopt(fd, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP, ipv6 ? IPV6_MTU_DISCOVER : IP_MTU_DISCOVER, &mode, &len) < 0)
            return -errno;
        if (mode != IP_PMTUDISC_DO && mode != IP_PMTUDISC_PROBE)
            return -EINVAL;
    }
    return 0;
}
int wd_security_path_create(struct wd_security_path** out, struct wd_security_control* control, enum wd_security_udp_domain domain, int fd,
                            uint64_t now_ns) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    struct wd_security_path_info state;
    int                          rc = wd_security_control_path_info(control, domain, &state);
    if (rc)
        return rc;
    if (wd_security_control_state(control) != WD_SECURITY_CONTROL_NEGOTIATING)
        return -EACCES;
    const uint64_t now = now_ns / WD_NSEC_PER_MSEC;
    if (state.server)
    {
        if (state.server_port)
            return -EALREADY;
        if (wd_security_control_queued(control))
            return -EAGAIN;
    }
    else
    {
        if (!state.offered)
            return -EAGAIN;
        if (now >= state.deadline_ms)
            return -ETIMEDOUT;
    }
    uint16_t port = 0;
    rc            = socket_port(fd, state.server && domain == WD_SECURITY_UDP_DOMAIN_MTU, &port);
    if (rc)
        return rc;
    if (!state.server && port != state.client_port)
        return -EACCES;
    struct wd_security_path* p = wd_security_secret_alloc(sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->control                    = control;
    p->domain                     = domain;
    p->fd                         = fd;
    p->server                     = state.server;
    p->peer                       = state.peer;
    p->peer.sin_port              = htons(state.server ? state.client_port : state.server_port);
    struct wd_security_keys* keys = wd_security_control_keys(control);
    rc = wd_security_rekey_init(&p->tx, keys, domain,
                                p->server ? WD_SECURITY_DIRECTION_SERVER_TO_CLIENT : WD_SECURITY_DIRECTION_CLIENT_TO_SERVER,
                                WD_SECURITY_UDP_SEAL, now);
    if (!rc)
        rc = wd_security_rekey_init(&p->rx, keys, domain,
                                    p->server ? WD_SECURITY_DIRECTION_CLIENT_TO_SERVER : WD_SECURITY_DIRECTION_SERVER_TO_CLIENT,
                                    WD_SECURITY_UDP_OPEN, now);
    if (!rc && state.server)
        rc = wd_security_control_path_offer(control, domain, port, now_ns);
    /* Initial tuple claims are intentionally not rolled back on failure. A
     * partially constructed path cannot recreate a key or reset a nonce. */
    if (rc)
    {
        wd_security_path_destroy(p);
        return rc;
    }
    p->registered = 1;
    wd_security_control_path_attach(control, domain, p);
    *out = p;
    return 0;
}
void wd_security_path_destroy(struct wd_security_path* p) {
    if (!p)
        return;
    if (p->registered)
    {
        wd_security_control_path_retire(p->control, p->domain);
        wd_security_control_path_attach(p->control, p->domain, NULL);
    }
    wd_security_path_retire_keys(p);
    wd_security_secret_free(p, sizeof(*p));
}
int wd_security_path_peer(const struct wd_security_path* p, int* fd, struct wd_endpoint* peer) {
    if (!fd || !peer)
        return -EINVAL;
    *fd = -1;
    memset(peer, 0, sizeof(*peer));
    struct wd_security_path_info state;
    int                          rc = info(p, &state);
    if (rc)
        return rc;
    if (!state.offered)
        return -EAGAIN;
    *fd   = p->fd;
    *peer = p->peer;
    return 0;
}
int wd_security_path_belongs(const struct wd_security_path* p, const struct wd_security_control* control) {
    struct wd_security_path_info state;
    return p && p->registered && p->control == control && !info(p, &state);
}
enum wd_security_udp_domain wd_security_path_domain(const struct wd_security_path* p) {
    return p ? p->domain : 0;
}
int wd_security_path_ready(const struct wd_security_path* p) {
    struct wd_security_path_info state;
    return !info(p, &state) && state.proven && state.confirmed;
}
uint64_t wd_security_path_deadline(const struct wd_security_path* p) {
    struct wd_security_path_info state;
    if (info(p, &state) || state.confirmed)
        return 0;
    if (p->server && state.offered && !state.proven && p->attempts < WD_SECURITY_PATH_MAX_ATTEMPTS)
    {
        const uint64_t next = p->attempts ? p->next_retry : state.deadline_ms - WD_SECURITY_PATH_TIMEOUT_MS;
        return next < state.deadline_ms ? next : state.deadline_ms;
    }
    return state.deadline_ms;
}
static int source_matches(struct wd_security_path* p, int fd, const struct wd_endpoint* source) {
    const int match = p && source && fd == p->fd && wd_endpoint_same_host(source, &p->peer) && source->sin_port == p->peer.sin_port;
    if (p && !match)
        ++p->endpoint_drops;
    return match;
}
static enum wd_security_udp_class challenge_class(const struct wd_security_path* p) {
    return p->domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_MAIN_CHALLENGE : WD_SECURITY_UDP_MTU_CHALLENGE;
}
static enum wd_security_udp_class response_class(const struct wd_security_path* p) {
    return p->domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_MAIN_RESPONSE : WD_SECURITY_UDP_MTU_RESPONSE;
}
static int pending(struct wd_security_path* p, uint64_t now, struct wd_security_path_info* state) {
    int rc = info(p, state);
    if (rc)
        return rc;
    if (!state->offered)
        return -EAGAIN;
    if (state->confirmed || wd_security_control_state(p->control) != WD_SECURITY_CONTROL_NEGOTIATING)
        return -EACCES;
    if (now >= state->deadline_ms)
    {
        p->token_live = 0;
        OPENSSL_cleanse(p->token, sizeof(p->token));
        return -ETIMEDOUT;
    }
    return 0;
}
int wd_security_path_challenge(struct wd_security_path* p, void* wire, size_t capacity, size_t* written, uint64_t now) {
    if (!written)
        return -EINVAL;
    *written = 0;
    if (!p || !wire || !p->server)
        return -EINVAL;
    struct wd_security_path_info state;
    int                          rc = pending(p, now, &state);
    if (rc)
        return rc;
    if (state.proven)
        return -EACCES;
    if (p->attempts >= WD_SECURITY_PATH_MAX_ATTEMPTS || now < p->next_retry)
        return -EAGAIN;
    if (capacity < WD_SECURITY_PATH_TOKEN_BYTES + WD_SECURITY_UDP_OVERHEAD_BYTES)
        return -ENOSPC;
    /* Only one live token: even a delayed response to a previous attempt
     * cannot validate a path. A failed/cancelled seal never refunds an attempt. */
    p->token_live = 0;
    OPENSSL_cleanse(p->token, sizeof(p->token));
    ++p->attempts;
    p->next_retry = wd_security_after(now, WD_SECURITY_PATH_RETRY_MS);
    if (RAND_bytes(p->token, (int)sizeof(p->token)) != 1)
    {
        OPENSSL_cleanse(p->token, sizeof(p->token));
        return -EIO;
    }
    rc = wd_security_udp_seal(p->tx.current, challenge_class(p), p->token, sizeof(p->token), wire, capacity, written, now);
    if (!rc)
        p->token_live = 1;
    else
        OPENSSL_cleanse(p->token, sizeof(p->token));
    return rc;
}
int wd_security_path_receive(struct wd_security_path* p, int fd, const struct wd_endpoint* source, const void* wire, size_t size,
                             void* reply, size_t capacity, size_t* written, uint64_t now) {
    if (!written)
        return -EINVAL;
    *written = 0;
    if (!source_matches(p, fd, source))
        return -EACCES;
    struct wd_security_path_info state;
    int                          rc = pending(p, now, &state);
    if (rc)
        return rc;
    if (p->server ? (!p->token_live || state.proven) : p->attempts >= WD_SECURITY_PATH_MAX_ATTEMPTS)
        return -EACCES;
    if (size != WD_SECURITY_PATH_TOKEN_BYTES + WD_SECURITY_UDP_OVERHEAD_BYTES)
        return -EPROTO;
    if (!p->server && (!reply || capacity < size))
        return -ENOSPC;
    unsigned char                 token[WD_SECURITY_PATH_TOKEN_BYTES];
    struct wd_security_udp_packet packet;
    size_t                        n;
    rc = wd_security_rekey_open(&p->rx, WD_SECURITY_UDP_CLASS_MASK(p->server ? response_class(p) : challenge_class(p)), wire, size, token,
                                sizeof(token), &n, &packet, now);
    if (rc)
        goto done;
    if (p->server)
    {
        if (CRYPTO_memcmp(token, p->token, sizeof(token)))
        {
            rc = -EACCES;
            goto done;
        }
        p->token_live = 0;
        OPENSSL_cleanse(p->token, sizeof(p->token));
        rc = wd_security_control_path_proven(p->control, p->domain, now);
    }
    else
    {
        /* Reordered earlier challenges must not elicit another response. */
        if (p->attempts && packet.number <= p->last_challenge)
        {
            rc = -EALREADY;
            goto done;
        }
        ++p->attempts;
        p->last_challenge = packet.number;
        rc                = wd_security_udp_seal(p->tx.current, response_class(p), token, sizeof(token), reply, capacity, written, now);
        if (!rc)
            rc = wd_security_control_path_proven(p->control, p->domain, now);
        if (rc && *written)
        {
            OPENSSL_cleanse(reply, *written);
            *written = 0;
        }
    }
done:
    OPENSSL_cleanse(token, sizeof(token));
    return rc;
}
int wd_security_path_confirm(struct wd_security_path* p, uint64_t now) {
    if (!p || !p->server)
        return -EINVAL;
    return wd_security_control_path_confirm(p->control, p->domain, now);
}
/* No packet operations after an expired transition, even if the control
 * event-loop deadline has not yet been serviced. Endpoint validation precedes
 * this check on receive, so arbitrary source addresses cannot close sessions. */
static int rekey_guard(struct wd_security_path* p, uint64_t now) {
    if ((p->tx.deadline && now >= p->tx.deadline) || (p->rx.deadline && now >= p->rx.deadline))
    {
        wd_security_control_close(p->control);
        return -ETIMEDOUT;
    }
    return 0;
}
static unsigned int bulk_mask(const struct wd_security_path* p) {
    if (!wd_security_path_ready(p))
        return 0;
    if (wd_security_control_state(p->control) == WD_SECURITY_CONTROL_ACTIVE)
        return p->domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_TILE) : 0;
    return 0;
}
int wd_security_path_seal_bulk(struct wd_security_path* p, enum wd_security_udp_class c, const void* first, size_t first_size,
                               const void* second, size_t second_size, void* wire, size_t capacity, size_t* written, uint64_t now) {
    if (!written)
        return -EINVAL;
    *written = 0;
    if (!p || !p->server || c < WD_SECURITY_UDP_TILE || c > WD_SECURITY_UDP_MTU || !(bulk_mask(p) & WD_SECURITY_UDP_CLASS_MASK(c)))
        return -EACCES;
    int rc = rekey_guard(p, now);
    if (rc)
        return rc;
    return wd_security_udp_seal_parts(p->tx.current, c, first, first_size, second, second_size, wire, capacity, written, now);
}
int wd_security_tile_seal(struct wd_security_path* p, const struct wd_security_tile* tile, const struct wd_buffer* encoded, size_t offset,
                          size_t size, uint8_t fragment, void* wire, size_t capacity, size_t* written, uint64_t now) {
    if (!written)
        return -EINVAL;
    *written = 0;
    if (!p || !p->server || !bulk_mask(p))
        return -EACCES;
    const struct wd_server_config_payload* cfg = wd_security_control_tile_config(p->control);
    if (!cfg)
        return -EACCES;
    if (!tile || !wire || !size || size > UINT16_MAX || !wd_buffer_range_valid(encoded, offset, size))
        return -EINVAL;
    if (tile->content_epoch != wd_security_control_tile_content_epoch(p->control))
        return -ESTALE;
    const size_t target = cfg->udp_payload_target;
    const size_t count  = (size + target - 1u) / target;
    if (!count || count > UINT8_MAX || fragment >= count)
        return -EPROTO;
    const size_t                      start  = (size_t)fragment * target;
    const size_t                      length = size - start > target ? target : size - start;
    struct wd_udp_tile_packet_decoded h      = {
        .session_id        = cfg->session_id,
        .connection_token  = cfg->connection_token,
        .content_epoch     = tile->content_epoch,
        .tile_size         = tile->tile_size,
        .tile_id           = tile->tile_id,
        .tile_pkt_id       = fragment,
        .tile_pkt_count    = (uint8_t)count,
        .tile_generation   = tile->generation,
        .tile_payload_size = (uint16_t)size,
        .payload_size      = (uint16_t)length,
        .flags             = tile->compressed ? WD_UDP_TILE_FLAG_COMPRESSED : 0,
    };
    if (!fragment && tile->input_sequence)
    {
        h.flags |= WD_UDP_TILE_FLAG_INPUT_SEQUENCE;
        h.input_sequence = tile->input_sequence;
    }
    h.header_size = wd_udp_tile_header_size_for_flags(h.flags);
    uint8_t header[WD_UDP_TILE_HEADER_MAX_SIZE];
    if (!wd_udp_tile_packet_encode_header(header, sizeof(header), &h) ||
        wd_tile_fragment_validate(&h, h.header_size + length, cfg->udp_payload_target, cfg) != WD_TILE_FRAGMENT_VALID)
        return -EPROTO;
    return wd_security_path_seal_bulk(p, WD_SECURITY_UDP_TILE, header, h.header_size, wd_buffer_const_data(encoded) + offset + start,
                                      length, wire, capacity, written, now);
}
int wd_security_tile_open(struct wd_security_path* p, int fd, const struct wd_endpoint* source, void* wire, size_t size,
                          struct wd_security_tile_packet* result, uint64_t now) {
    if (!result)
        return -EINVAL;
    memset(result, 0, sizeof(*result));
    if (!source_matches(p, fd, source) || p->server || !bulk_mask(p))
        return -EACCES;
    const struct wd_server_config_payload* cfg = wd_security_control_tile_config(p->control);
    if (!cfg)
        return -EACCES;
    if (!wire || size <= WD_SECURITY_UDP_OVERHEAD_BYTES + WD_UDP_TILE_HEADER_MIN_SIZE ||
        size > (size_t)cfg->udp_payload_target + WD_UDP_TILE_HEADER_MAX_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES)
        return -EPROTO;
    uint8_t*                       body   = (uint8_t*)wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE;
    struct wd_security_tile_packet packet = {0};
    int                            rc     = rekey_guard(p, now);
    if (rc)
        return rc;
    rc = wd_security_rekey_open(&p->rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_TILE), wire, size, body,
                                size - WD_SECURITY_UDP_OVERHEAD_BYTES, &packet.size, &packet.security, now);
    if (rc)
        return rc;
    if (!wd_udp_tile_packet_decode(body, packet.size, &packet.header) ||
        wd_tile_fragment_validate(&packet.header, packet.size, cfg->udp_payload_target, cfg) != WD_TILE_FRAGMENT_VALID)
        rc = -EPROTO;
    else if (packet.header.content_epoch < wd_security_control_tile_content_epoch(p->control))
        rc = -ESTALE;
    if (rc)
    {
        OPENSSL_cleanse(body, packet.size);
        return rc;
    }
    packet.plaintext = body;
    *result          = packet;
    return 0;
}
int wd_security_path_replay_grow(struct wd_security_path* p, uint64_t peak_packets_per_second) {
    if (!p || p->server || !wd_security_path_ready(p))
        return -EACCES;
    return wd_security_rekey_grow(&p->rx, peak_packets_per_second);
}

struct wd_security_probe_round* wd_security_path_probe_round(struct wd_security_path* p, int server) {
    if (!p || p->server != server || !wd_security_path_ready(p) || wd_security_control_state(p->control) != WD_SECURITY_CONTROL_NEGOTIATING)
        return NULL;
    return wd_security_control_probe_round(p->control, p->domain);
}
int wd_security_path_probe_send_ready(struct wd_security_path* p) {
    return p && p->server && !wd_security_control_queued(p->control) && !wd_security_control_pending_ciphertext(p->control);
}
int wd_security_path_probe_seal(struct wd_security_path* p, const void* plain, size_t size, void* wire, size_t capacity, size_t* written,
                                uint64_t now) {
    if (!wd_security_path_probe_round(p, 1))
        return -EACCES;
    int rc = rekey_guard(p, now);
    if (rc)
        return rc;
    return wd_security_udp_seal(p->tx.current, p->domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_THROUGHPUT : WD_SECURITY_UDP_MTU,
                                plain, size, wire, capacity, written, now);
}
int wd_security_path_probe_open(struct wd_security_path* p, int fd, const struct wd_endpoint* source, void* wire, size_t size,
                                size_t* written, uint64_t now) {
    if (!source_matches(p, fd, source) || !wd_security_path_probe_round(p, 0))
        return -EACCES;
    if (!wire || size < WD_SECURITY_UDP_OVERHEAD_BYTES)
        return -EINVAL;
    struct wd_security_udp_packet packet;
    int                           rc = rekey_guard(p, now);
    if (rc)
        return rc;
    return wd_security_rekey_open(
        &p->rx, WD_SECURITY_UDP_CLASS_MASK(p->domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_THROUGHPUT : WD_SECURITY_UDP_MTU),
        wire, size, (uint8_t*)wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE, size - WD_SECURITY_UDP_OVERHEAD_BYTES, written, &packet, now);
}

void wd_security_path_retire_keys(struct wd_security_path* p) {
    if (!p)
        return;
    wd_security_rekey_clear(&p->tx);
    wd_security_rekey_clear(&p->rx);
    p->token_live = 0;
    OPENSSL_cleanse(p->token, sizeof(p->token));
}
uint64_t wd_security_path_rekey_deadline(const struct wd_security_path* p) {
    if (!wd_security_path_ready(p))
        return 0;
    return wd_security_earlier(wd_security_rekey_deadline(&p->tx), wd_security_rekey_deadline(&p->rx));
}
static void put_epoch(uint8_t out[4], uint32_t epoch) {
    for (size_t i = 0; i < 4; ++i)
    {
        out[i] = (uint8_t)epoch;
        epoch >>= 8;
    }
}
static uint32_t get_epoch(const uint8_t in[4]) {
    uint32_t n = 0;
    for (size_t i = 0; i < 4; ++i)
        n |= (uint32_t)in[i] << (8u * i);
    return n;
}
static int service_direction(struct wd_security_path* p, struct wd_security_rekey* r, uint64_t now_ns) {
    int type = wd_security_rekey_service(r, now_ns / WD_NSEC_PER_MSEC);
    if (type <= 0)
        return type;
    if (wd_security_control_queued(p->control))
        return 0;
    int rc;
    if (type == WD_SECURITY_MSG_REKEY_REQUEST)
    {
        struct wd_security_rekey_request_wire w = {.domain = (uint8_t)p->domain, .direction = (uint8_t)r->direction};
        if (wd_security_control_sid(p->control, w.sid))
            return -EACCES;
        put_epoch(w.current_epoch_le, r->epoch);
        rc = wd_security_control_queue_rekey(p->control, (uint16_t)type, &w, sizeof(w), now_ns);
    }
    else
    {
        struct wd_security_rekey_transition_wire w = {.domain = (uint8_t)p->domain, .direction = (uint8_t)r->direction};
        if (wd_security_control_sid(p->control, w.sid))
            return -EACCES;
        put_epoch(w.old_epoch_le, r->target - 1u);
        put_epoch(w.next_epoch_le, r->target);
        rc = wd_security_control_queue_rekey(p->control, (uint16_t)type, &w, sizeof(w), now_ns);
    }
    if (rc)
        return rc;
    wd_security_rekey_sent(r, (uint16_t)type);
    return 1;
}
int wd_security_path_rekey_service(struct wd_security_path* p, uint64_t now_ns) {
    if (!wd_security_path_ready(p))
        return 0;
    int tx = service_direction(p, &p->tx, now_ns);
    if (tx < 0)
        return tx;
    int rx = service_direction(p, &p->rx, now_ns);
    return rx < 0 ? rx : tx | rx;
}
int wd_security_path_rekey_receive(struct wd_security_path* p, uint16_t type, const void* payload, uint64_t now_ms) {
    if (!wd_security_path_ready(p))
        return -EPROTO;
    const uint8_t*            bytes = payload;
    const uint8_t             dir   = bytes[WD_SECURITY_SID_BYTES + 1u];
    struct wd_security_rekey* r     = dir == p->tx.direction ? &p->tx : dir == p->rx.direction ? &p->rx : NULL;
    if (!r)
        return -EPROTO;
    if (type == WD_SECURITY_MSG_REKEY_REQUEST)
    {
        struct wd_security_rekey_request_wire w;
        memcpy(&w, payload, sizeof(w));
        return wd_security_rekey_receive(r, type, get_epoch(w.current_epoch_le), 0, now_ms);
    }
    struct wd_security_rekey_transition_wire w;
    memcpy(&w, payload, sizeof(w));
    return wd_security_rekey_receive(r, type, get_epoch(w.old_epoch_le), get_epoch(w.next_epoch_le), now_ms);
}
int wd_security_path_request_rekey(struct wd_security_path* p, enum wd_security_udp_operation op) {
    if (!wd_security_path_ready(p))
        return -EACCES;
    if (op != WD_SECURITY_UDP_SEAL && op != WD_SECURITY_UDP_OPEN)
        return -EINVAL;
    struct wd_security_rekey* r = op == WD_SECURITY_UDP_SEAL ? &p->tx : &p->rx;
    if (!r->deadline)
        r->force = 1;
    return 0;
}

void wd_security_path_rekey_activated(struct wd_security_path* p, const void* payload) {
    if (!p || !p->tx.current)
        return;
    const uint8_t* bytes = payload;
    if (bytes[WD_SECURITY_SID_BYTES + 1u] == p->tx.direction)
        wd_security_rekey_activated(&p->tx);
}

void wd_security_path_get_metrics(const struct wd_security_path* p, struct wd_security_path_metrics* out) {
    if (!out)
        return;
    *out = (struct wd_security_path_metrics){0};
    if (!p)
        return;
    wd_security_rekey_get_metrics(&p->tx, &out->tx);
    wd_security_rekey_get_metrics(&p->rx, &out->rx);
    out->endpoint_drops = p->endpoint_drops;
}
