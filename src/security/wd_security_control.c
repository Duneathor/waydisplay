#include "waydisplay/wd_endpoint.h"
#include "wd_security_control.h"
#include "waydisplay/wd_generation.h"

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_protocol_dispatch.h"
#include "waydisplay/wd_tile.h"
#include "wd_security_auxiliary.h"
#include "wd_security_memory.h"
#include "wd_security_path_control.h"
#include "wd_security_probe_internal.h"
#include "wd_security_socket.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_control {
    const struct wd_security_backend* backend;
    struct wd_security_auth_pool*     pool;
    struct wd_security_socket         socket;
    struct wd_security_auth*          auth;
    struct wd_security_keys*          keys;
    struct wd_tcp_reader              reader;
    struct wd_tcp_message             deferred_probe_report;
    enum wd_security_control_state    state;
    int                               server, error;
    struct wd_endpoint                peer;
    uint16_t                          frame_type;
    int                               hello, config, pause_negotiation_read;
    uint8_t                           tile_request;
    struct wd_server_config_payload   tile_config;
    uint64_t                          applied_config_epoch, tile_content_epoch;
    uint16_t                          client_port;
    struct wd_security_path_info      paths[2];
    struct wd_security_path*          path_owners[2];
    struct wd_security_probe_round    probes[2];
    int                               path_frame;
    uint64_t                          frame_deadline, failure_deadline;
    struct wd_buffer*                 frame;
    size_t                            frame_offset, password_size;
    unsigned char                     password[WD_SECURITY_PASSWORD_MAX_BYTES];
};
static int application(const struct wd_security_control* c) {
    return c && (c->state == WD_SECURITY_CONTROL_NEGOTIATING || c->state == WD_SECURITY_CONTROL_ACTIVE);
}
static void release_frame(struct wd_security_control* c) {
    wd_buffer_release(c->frame);
    c->frame          = NULL;
    c->frame_offset   = 0;
    c->frame_deadline = 0;
    c->frame_type     = 0;
    c->path_frame     = 0;
}
static int stop(struct wd_security_control* c, int error) {
    if (c->state == WD_SECURITY_CONTROL_CLOSED)
        return c->error;
    c->state = WD_SECURITY_CONTROL_CLOSED;
    c->error = error;
    for (size_t i = 0; i < 2; ++i)
        wd_security_path_retire_keys(c->path_owners[i]);
    wd_security_keys_close(c->keys);
    wd_security_auth_close(c->auth);
    wd_security_socket_close(&c->socket);
    wd_security_tls_destroy(c->socket.tls);
    c->socket.tls = NULL;
    release_frame(c);
    wd_tcp_reader_reset(&c->reader);
    wd_tcp_message_release(&c->deferred_probe_report);
    OPENSSL_cleanse(c->password, sizeof(c->password));
    c->password_size = 0;
    /* Keep the revoked auth/keys shells until dependent owners retire. TLS
     * secrets are already destroyed; closed auth no longer borrows SSL. */
    return error;
}
void wd_security_control_close(struct wd_security_control* c) {
    if (c)
        (void)stop(c, -ECANCELED);
}
void wd_security_control_destroy(struct wd_security_control* c) {
    if (!c)
        return;
    wd_security_control_close(c);
    wd_security_keys_destroy(c->keys);
    wd_security_auth_destroy(c->auth);
    wd_tcp_reader_destroy(&c->reader);
    wd_security_secret_free(c, sizeof(*c));
}
static int create(struct wd_security_control** out, int fd, const struct wd_security_backend* backend) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (fd < 0 || !backend)
        return -EINVAL;
    struct wd_endpoint peer;
    int      rc = wd_security_socket_validate(fd, &peer);
    if (rc)
        return rc;
    struct wd_security_control* c = wd_security_secret_alloc(sizeof(*c));
    if (!c)
        return -ENOMEM;
    c->socket.fd = -1;
    c->backend   = backend;
    c->peer      = peer;
    c->state     = WD_SECURITY_CONTROL_HANDSHAKE;
    wd_tcp_reader_init(&c->reader, WD_TCP_MAX_PAYLOAD_SIZE);
    c->reader.sensitive_payloads = true;
    *out                         = c;
    return 0;
}
int wd_security_control_accept(struct wd_security_control** out, int fd, const struct wd_security_backend* backend,
                               const struct wd_security_tls_server* profile, struct wd_security_auth_pool* pool, uint64_t now) {
    if (!pool || !profile)
    {
        if (out)
            *out = NULL;
        return -EINVAL;
    }
    int rc = create(out, fd, backend);
    if (rc)
        return rc;
    struct wd_security_control* c = *out;
    c->server                     = 1;
    c->pool                       = pool;
    rc                            = wd_security_tls_accept(&c->socket.tls, profile, now / WD_NSEC_PER_MSEC);
    if (rc)
    {
        wd_security_control_destroy(c);
        *out = NULL;
        return rc;
    }
    c->socket.fd = fd;
    return 0;
}
int wd_security_control_route(struct wd_security_control* c, uint64_t now, enum wd_security_channel_class* channel) {
    if (!c || !channel || !c->server || c->state != WD_SECURITY_CONTROL_HANDSHAKE || !c->socket.tls)
        return -EINVAL;
    *channel = 0;
    if (c->socket.output_deadline && now >= c->socket.output_deadline)
        return -ETIMEDOUT;
    int written = wd_security_socket_output(&c->socket, now);
    if (written < 0)
        return written;
    int read = wd_security_socket_input(&c->socket);
    if (read < 0)
        return read;
    int rc = wd_security_tls_handshake(c->socket.tls, now / WD_NSEC_PER_MSEC);
    wd_security_socket_arm(&c->socket, now);
    if (rc == 1)
    {
        *channel = wd_security_tls_channel(c->socket.tls);
        return *channel ? 2 : -EPROTO;
    }
    return rc == -EAGAIN ? (written || read ? 2 : 0) : rc;
}
int wd_security_control_take_auxiliary(struct wd_security_control* c, struct wd_security_auxiliary** out,
                                       struct wd_security_control* parent) {
    if (!c || !c->server || c->state != WD_SECURITY_CONTROL_HANDSHAKE)
        return -EINVAL;
    return wd_security_auxiliary_adopt(out, &c->socket, wd_security_control_keys(parent), wd_security_control_negotiated_config(parent));
}
int wd_security_control_connect(struct wd_security_control** out, int fd, const struct wd_security_backend* backend,
                                const struct wd_security_pin* pin, const unsigned char* password, size_t length, uint64_t now) {
    if (!pin || !wd_security_password_valid(password, length))
    {
        if (out)
            *out = NULL;
        return -EINVAL;
    }
    int rc = create(out, fd, backend);
    if (rc)
        return rc;
    struct wd_security_control* c = *out;
    rc                            = wd_security_tls_connect(&c->socket.tls, WD_SECURITY_CHANNEL_CONTROL, pin, now / WD_NSEC_PER_MSEC);
    if (rc)
    {
        wd_security_control_destroy(c);
        *out = NULL;
        return rc;
    }
    memcpy(c->password, password, length);
    c->password_size = length;
    c->socket.fd     = fd;
    return 0;
}
enum wd_security_control_state wd_security_control_state(const struct wd_security_control* c) {
    return c ? c->state : WD_SECURITY_CONTROL_CLOSED;
}
int wd_security_control_fd(const struct wd_security_control* c) {
    return c ? c->socket.fd : -1;
}
size_t wd_security_control_pending_ciphertext(const struct wd_security_control* c) {
    return c ? wd_security_socket_pending(&c->socket) : 0;
}
short wd_security_control_events(const struct wd_security_control* c) {
    return c ? wd_security_socket_events(&c->socket, c->state != WD_SECURITY_CONTROL_FAILURE_FLUSH) : 0;
}
static uint64_t frame_deadline_ns(const struct wd_security_control* c) {
    if (!c || c->state == WD_SECURITY_CONTROL_CLOSED)
        return 0;
    uint64_t phase = 0;
    if (c->state == WD_SECURITY_CONTROL_HANDSHAKE && !wd_security_tls_channel(c->socket.tls))
        phase = wd_security_ms_ns(wd_security_tls_deadline(c->socket.tls));
    else if (c->state == WD_SECURITY_CONTROL_FAILURE_FLUSH)
        phase = c->failure_deadline;
    else
        phase = wd_security_ms_ns(wd_security_auth_deadline(c->auth));
    return wd_security_earlier(wd_security_earlier(phase, c->frame_deadline),
                               wd_security_earlier(c->socket.output_deadline, wd_tcp_reader_deadline_ns(&c->reader)));
}
uint64_t wd_security_control_deadline_ns(const struct wd_security_control* c) {
    uint64_t deadline = frame_deadline_ns(c);
    if (c && c->state != WD_SECURITY_CONTROL_CLOSED)
        deadline = wd_security_earlier(deadline, wd_security_ms_ns(wd_security_tls_rekey_deadline(c->socket.tls)));
    if (application(c))
        for (size_t i = 0; i < 2; ++i)
            deadline = wd_security_earlier(deadline, wd_security_ms_ns(wd_security_path_rekey_deadline(c->path_owners[i])));
    return deadline;
}
int wd_security_control_sid(const struct wd_security_control* c, unsigned char sid[WD_SECURITY_SID_BYTES]) {
    return wd_security_auth_sid(c ? c->auth : NULL, sid);
}
int wd_security_control_admit(struct wd_security_control* c, uint64_t now) {
    if (!c || c->state != WD_SECURITY_CONTROL_AUTH_READY)
        return -EACCES;
    if (now >= wd_security_ms_ns(wd_security_auth_deadline(c->auth)))
        return stop(c, -ETIMEDOUT);
    int rc = wd_security_keys_create(&c->keys, c->backend, c->auth);
    if (!rc)
        rc = wd_security_auth_begin_negotiation(c->auth, now / WD_NSEC_PER_MSEC);
    if (rc)
        return stop(c, rc);
    c->state                       = WD_SECURITY_CONTROL_NEGOTIATING;
    c->reader.security_path_frames = true;
    c->reader.max_payload_size = wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_NEGOTIATION,
                                                                 c->server ? WD_PROTOCOL_CLIENT_TO_SERVER : WD_PROTOCOL_SERVER_TO_CLIENT);
    return 0;
}
struct wd_security_keys* wd_security_control_keys(struct wd_security_control* c) {
    return application(c) ? c->keys : NULL;
}
void wd_security_control_pause_negotiation_read(struct wd_security_control* c) {
    if (c && c->state == WD_SECURITY_CONTROL_NEGOTIATING)
        c->pause_negotiation_read = 1;
}
int wd_security_control_mark_active(struct wd_security_control* c, uint64_t now) {
    if (!c || c->state != WD_SECURITY_CONTROL_NEGOTIATING || !c->hello || !c->config || c->frame ||
        wd_tcp_reader_has_partial_frame(&c->reader) ||
        (c->tile_config.tile_transport != WD_TILE_TCP &&
         (!c->paths[0].confirmed || c->tile_config.server_udp_port != c->paths[0].server_port ||
          c->tile_config.udp_payload_target > wd_security_probe_selected_payload(c))) || (c->probes[0].started && !c->probes[0].reported) ||
        (c->probes[1].started && !c->probes[1].reported) ||
        (c->paths[1].server_port && !c->paths[1].retired && !c->paths[1].confirmed && now / WD_NSEC_PER_MSEC < c->paths[1].deadline_ms))
        return -EACCES;
    int rc = wd_security_auth_mark_active(c->auth, now / WD_NSEC_PER_MSEC);
    if (rc)
        return stop(c, rc);
    wd_security_control_path_retire(c, WD_SECURITY_UDP_DOMAIN_MTU);
    c->state                   = WD_SECURITY_CONTROL_ACTIVE;
    c->reader.max_payload_size = wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                 c->server ? WD_PROTOCOL_CLIENT_TO_SERVER : WD_PROTOCOL_SERVER_TO_CLIENT);
    return 0;
}
static int allowed(const struct wd_security_control* c, uint16_t type, uint32_t size, int outgoing) {
    if (!application(c))
        return 0;
    enum wd_protocol_phase phase   = c->state == WD_SECURITY_CONTROL_ACTIVE ? WD_PROTOCOL_PHASE_ESTABLISHED : WD_PROTOCOL_PHASE_NEGOTIATION;
    enum wd_protocol_direction dir = c->server == outgoing ? WD_PROTOCOL_SERVER_TO_CLIENT : WD_PROTOCOL_CLIENT_TO_SERVER;
    if (!wd_protocol_message_allowed(type, WD_PROTOCOL_CHANNEL_CONTROL, phase, dir, size))
        return 0;
    if (!c->hello)
        return type == WD_MSG_CLIENT_HELLO;
    return type != WD_MSG_CLIENT_HELLO;
}
/* Tile configuration is committed only by authenticated SERVER_CONFIG and
 * CONFIG_APPLIED frames, never by data-plane packets. */
static int tile_config_valid(const struct wd_server_config_payload* cfg) {
    uint8_t code;
    return cfg->session_id && cfg->connection_token && cfg->config_epoch && cfg->content_epoch && cfg->server_udp_port && cfg->width &&
           cfg->height && cfg->width <= WD_MAX_RENDER_WIDTH && cfg->height <= WD_MAX_RENDER_HEIGHT &&
           wd_tile_size_code_for_dimensions(cfg->tile_width, cfg->tile_height, &code) &&
           cfg->tiles_x == wd_tiles_for_width_with_tile(cfg->width, cfg->tile_width) &&
           cfg->tiles_y == wd_tiles_for_height_with_tile(cfg->height, cfg->tile_height) && cfg->total_tiles &&
           cfg->total_tiles == wd_total_tiles_for_size_with_tile(cfg->width, cfg->height, cfg->tile_width, cfg->tile_height) &&
           cfg->pixel_format == WD_PIXEL_FORMAT_XRGB8888 && cfg->compression_mode == WD_COMPRESSION_ZSTD && cfg->zstd_level &&
           cfg->zstd_level <= 22u && cfg->udp_payload_target >= WD_MIN_PROBED_UDP_PAYLOAD &&
           (cfg->tile_transport == WD_TILE_TCP ? cfg->udp_payload_target == WD_TCP_TILE_PAYLOAD_MAX :
            cfg->udp_payload_target <= WD_SECURITY_UDP_TILE_PAYLOAD_MAX);
}
const struct wd_server_config_payload* wd_security_control_negotiated_config(const struct wd_security_control* c) {
    return application(c) && c->config ? &c->tile_config : NULL;
}
const struct wd_server_config_payload* wd_security_control_tile_config(const struct wd_security_control* c) {
    if (!c || c->state != WD_SECURITY_CONTROL_ACTIVE || !c->config || c->tile_config.tile_transport == WD_TILE_TCP || !c->paths[0].confirmed || c->frame_type == WD_MSG_SERVER_CONFIG ||
        c->applied_config_epoch != c->tile_config.config_epoch || c->tile_config.server_udp_port != c->paths[0].server_port ||
        c->tile_config.udp_payload_target > wd_security_probe_selected_payload(c))
        return NULL;
    return &c->tile_config;
}
uint64_t wd_security_control_tile_content_epoch(const struct wd_security_control* c) {
    return application(c) && c->config ? c->tile_content_epoch : 0;
}
int wd_security_control_advance_tile_content(struct wd_security_control* c, uint64_t epoch) {
    if (!c || c->state != WD_SECURITY_CONTROL_ACTIVE || !c->config)
        return -EACCES;
    if (!epoch || epoch < c->tile_content_epoch)
        return -ESTALE;
    c->tile_content_epoch = epoch;
    return 0;
}
static int tile_control_check(const struct wd_security_control* c, uint16_t type, const void* payload, uint32_t size) {
    if (type == WD_MSG_SERVER_CONFIG)
    {
        struct wd_server_config_payload cfg;
        if (size != sizeof(cfg))
            return -EPROTO;
        memcpy(&cfg, payload, sizeof(cfg));
        if (!tile_config_valid(&cfg) || !wd_tile_transport_matches(c->tile_request, cfg.tile_transport) ||
            (c->config && cfg.tile_transport != c->tile_config.tile_transport) || (c->paths[0].server_port && cfg.server_udp_port != c->paths[0].server_port))
            return -EPROTO;
        if (c->config && (cfg.session_id != c->tile_config.session_id || cfg.connection_token != c->tile_config.connection_token ||
                          cfg.config_epoch <= c->tile_config.config_epoch || cfg.content_epoch < c->tile_config.content_epoch))
            return -EPROTO;
    }
    else if (type == WD_MSG_TCP_TILE)
    {
        if (!c->config || c->tile_config.tile_transport != WD_TILE_TCP || !wd_tcp_tile_valid(payload, size))
            return -EPROTO;
    }
    else if (type == WD_MSG_TILE_REPAIR_REQUEST)
    {
        struct wd_tile_repair_request_payload_header h;
        if (size < sizeof(h))
            return -EPROTO;
        memcpy(&h, payload, sizeof(h));
        struct wd_tile_repair_entry entries[WD_GENERATION_BATCH];
        if (!wd_generation_unpack(entries, (const uint8_t*)payload + sizeof(h), size - sizeof(h), h.request_count))
            return -EPROTO;
        const struct wd_server_config_payload* cfg = wd_security_control_tile_config(c);
        if (!cfg || h.session_id != cfg->session_id || h.connection_token != cfg->connection_token ||
            h.content_epoch != c->tile_content_epoch)
            return -ESTALE;
        if (!wd_tile_repair_count_is_valid(h.request_count, cfg->total_tiles))
            return -EPROTO;
        for (uint16_t i = 0; i < h.request_count; ++i)
        {
            if (entries[i].tile_id >= cfg->total_tiles)
                return -EPROTO;
        }
    }
    return 0;
}
static void note_frame(struct wd_security_control* c, uint16_t type, const void* payload, uint64_t now, void* received) {
    wd_security_probe_control_note(c, type, payload, now, received);
    if (type == WD_MSG_CLIENT_HELLO)
    {
        struct wd_client_hello_payload hello;
        memcpy(&hello, payload, sizeof(hello));
        c->hello       = 1;
        c->tile_request = hello.tile_transport;
        c->client_port = hello.client_udp_port;
    }
    if (type == WD_MSG_SERVER_CONFIG)
    {
        memcpy(&c->tile_config, payload, sizeof(c->tile_config));
        if (c->tile_content_epoch < c->tile_config.content_epoch)
            c->tile_content_epoch = c->tile_config.content_epoch;
        c->config               = 1;
        c->applied_config_epoch = 0;
    }
    else if (type == WD_MSG_CONFIG_APPLIED && c->config)
    {
        struct wd_config_applied_payload applied;
        memcpy(&applied, payload, sizeof(applied));
        if (wd_config_applied_matches(&applied, c->tile_config.session_id, c->tile_config.connection_token, c->tile_config.config_epoch))
            c->applied_config_epoch = applied.config_epoch;
    }
}
int wd_security_control_queue(struct wd_security_control* c, struct wd_buffer* frame, uint64_t now) {
    if (!application(c))
        return -EACCES;
    if (c->frame)
        return -EAGAIN;
    for (size_t i = 0; i < 2; ++i)
    {
        int rc = wd_security_path_rekey_service(c->path_owners[i], now);
        if (rc < 0)
            return stop(c, rc);
        if (rc > 0)
            return -EAGAIN;
    }
    const size_t         size = wd_buffer_size(frame);
    const unsigned char* data = wd_buffer_const_data(frame);
    struct wd_tcp_header header;
    if (!data || size < WD_TCP_HEADER_WIRE_SIZE || !wd_tcp_header_decode(data, &header) || header.magic != WD_TCP_MAGIC ||
        header.protocol_version != WD_PROTOCOL_VERSION || size - WD_TCP_HEADER_WIRE_SIZE != header.payload_size ||
        !allowed(c, header.message_type, header.payload_size, 1) ||
        !wd_protocol_payload_validate(header.message_type, data + WD_TCP_HEADER_WIRE_SIZE, header.payload_size) ||
        wd_security_probe_control_check(c, header.message_type, data + WD_TCP_HEADER_WIRE_SIZE, now, 1))
        return -EPROTO;
    int tile_rc = tile_control_check(c, header.message_type, data + WD_TCP_HEADER_WIRE_SIZE, header.payload_size);
    if (tile_rc)
        return tile_rc;
    c->frame          = wd_buffer_retain(frame);
    c->frame_offset   = 0;
    c->frame_deadline = wd_security_after(now, WD_TCP_FRAME_MAX_LIFETIME_NS);
    c->frame_type     = header.message_type;
    return 0;
}
static int path_domain(enum wd_security_udp_domain domain) {
    return domain == WD_SECURITY_UDP_DOMAIN_MAIN || domain == WD_SECURITY_UDP_DOMAIN_MTU;
}
int wd_security_control_path_info(const struct wd_security_control* c, enum wd_security_udp_domain domain,
                                  struct wd_security_path_info* info) {
    if (!info || !path_domain(domain))
        return -EINVAL;
    memset(info, 0, sizeof(*info));
    if (!application(c) || !c->hello || !c->client_port || !wd_security_keys_live(c->keys))
        return -EACCES;
    if (c->paths[domain - 1u].retired)
        return -EACCES;
    *info             = c->paths[domain - 1u];
    info->peer        = c->peer;
    info->client_port = c->client_port;
    info->server      = c->server;
    return 0;
}
static uint16_t path_port(const uint8_t bytes[2]) {
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}
static void put_port(uint8_t bytes[2], uint16_t port) {
    bytes[0] = (uint8_t)port;
    bytes[1] = (uint8_t)(port >> 8);
}
static int queue_path(struct wd_security_control* c, uint16_t type, const void* payload, size_t size, uint64_t now) {
    if (c->frame)
        return -EAGAIN;
    struct wd_buffer* b = wd_buffer_alloc(WD_SECURITY_TCP_HEADER_WIRE_SIZE + size);
    if (!b)
        return -ENOMEM;
    /* Security-v1 fields are explicitly little endian. */
    uint8_t* data  = wd_buffer_data(b);
    uint32_t magic = WD_SECURITY_TCP_MAGIC;
    for (size_t i = 0; i < 4; ++i)
    {
        data[i] = (uint8_t)magic;
        magic >>= 8;
    }
    put_port(data + 4, WD_SECURITY_PROTOCOL_VERSION);
    put_port(data + 6, type);
    uint32_t length = (uint32_t)size;
    for (size_t i = 0; i < 4; ++i)
    {
        data[8 + i] = (uint8_t)length;
        length >>= 8;
    }
    memcpy(data + WD_SECURITY_TCP_HEADER_WIRE_SIZE, payload, size);
    c->frame          = b;
    c->frame_offset   = 0;
    c->frame_type     = type;
    c->path_frame     = 1;
    c->frame_deadline = wd_security_after(now, WD_TCP_FRAME_MAX_LIFETIME_NS);
    return 0;
}
int wd_security_control_path_offer(struct wd_security_control* c, enum wd_security_udp_domain domain, uint16_t port, uint64_t now) {
    struct wd_security_path_info info;
    int                          rc = wd_security_control_path_info(c, domain, &info);
    if (rc)
        return rc;
    if (!info.server || c->state != WD_SECURITY_CONTROL_NEGOTIATING || !port || info.server_port ||
        c->paths[2u - (unsigned int)domain].server_port == port)
        return -EACCES;
    struct wd_security_path_offer_wire offer = {.domain = (uint8_t)domain};
    if (wd_security_control_sid(c, offer.sid))
        return -EACCES;
    put_port(offer.server_port_le, port);
    put_port(offer.client_port_le, info.client_port);
    rc = queue_path(c, WD_SECURITY_MSG_PATH_OFFER, &offer, sizeof(offer), now);
    if (!rc)
    {
        c->paths[domain - 1u].server_port = port;
        c->paths[domain - 1u].deadline_ms = wd_security_after(now / WD_NSEC_PER_MSEC, WD_SECURITY_PATH_TIMEOUT_MS);
    }
    return rc;
}
int wd_security_control_path_proven(struct wd_security_control* c, enum wd_security_udp_domain domain, uint64_t now) {
    struct wd_security_path_info info;
    int                          rc = wd_security_control_path_info(c, domain, &info);
    if (rc)
        return rc;
    if (!info.offered || info.confirmed || c->state != WD_SECURITY_CONTROL_NEGOTIATING)
        return -EACCES;
    if (now >= info.deadline_ms)
        return -ETIMEDOUT;
    c->paths[domain - 1u].proven = 1;
    return 0;
}
int wd_security_control_path_confirm(struct wd_security_control* c, enum wd_security_udp_domain domain, uint64_t now) {
    struct wd_security_path_info info;
    int                          rc = wd_security_control_path_info(c, domain, &info);
    if (rc)
        return rc;
    if (!info.server || !info.proven || info.confirmed || c->state != WD_SECURITY_CONTROL_NEGOTIATING)
        return -EACCES;
    if (now / WD_NSEC_PER_MSEC >= info.deadline_ms)
        return -ETIMEDOUT;
    struct wd_security_path_ok_wire ok = {.domain = (uint8_t)domain};
    if (wd_security_control_sid(c, ok.sid))
        return -EACCES;
    return queue_path(c, WD_SECURITY_MSG_PATH_OK, &ok, sizeof(ok), now);
}
void wd_security_control_path_retire(struct wd_security_control* c, enum wd_security_udp_domain domain) {
    if (!c || !path_domain(domain))
        return;
    struct wd_security_path_info* p = &c->paths[domain - 1u];
    p->retired                      = 1;
    p->confirmed                    = 0;
    wd_security_path_retire_keys(c->path_owners[domain - 1u]);
    if (domain == WD_SECURITY_UDP_DOMAIN_MAIN && application(c))
        wd_security_control_close(c);
}
void wd_security_control_path_attach(struct wd_security_control* c, enum wd_security_udp_domain domain, struct wd_security_path* path) {
    if (c && path_domain(domain))
        c->path_owners[domain - 1u] = path;
}
int wd_security_control_queue_rekey(struct wd_security_control* c, uint16_t type, const void* payload, size_t size, uint64_t now) {
    if (!application(c))
        return -EACCES;
    const uint8_t* bytes = payload;
    if (!bytes || type < WD_SECURITY_MSG_REKEY_PREPARE || type > WD_SECURITY_MSG_REKEY_REQUEST ||
        size != (type == WD_SECURITY_MSG_REKEY_REQUEST ? sizeof(struct wd_security_rekey_request_wire)
                                                       : sizeof(struct wd_security_rekey_transition_wire)) ||
        !path_domain((enum wd_security_udp_domain)bytes[WD_SECURITY_SID_BYTES]))
        return -EINVAL;
    int rc = queue_path(c, type, payload, size, now);
    if (!rc)
        c->path_frame = 2;
    return rc;
}
static int receive_rekey(struct wd_security_control* c, const struct wd_tcp_message* m, uint64_t now) {
    unsigned char sid[WD_SECURITY_SID_BYTES];
    if (!application(c) || wd_security_control_sid(c, sid) || CRYPTO_memcmp(sid, m->payload, sizeof(sid)))
        return -EPROTO;
    enum wd_security_udp_domain domain = (enum wd_security_udp_domain)m->payload[WD_SECURITY_SID_BYTES];
    if (!path_domain(domain))
        return -EPROTO;
    /* RESULT and rekey messages on opposite TCP directions can cross. A
     * retired optional MTU path has no keys to install or acknowledge.
     * Consume only canonical, correctly directed late messages; never revive
     * the path. MAIN retirement always closes control instead. */
    if (domain == WD_SECURITY_UDP_DOMAIN_MTU && c->paths[1].retired && c->paths[1].offered)
    {
        const int     sender   = m->message_type == WD_SECURITY_MSG_REKEY_READY || m->message_type == WD_SECURITY_MSG_REKEY_REQUEST;
        const uint8_t expected = (c->server == sender) ? WD_SECURITY_DIRECTION_SERVER_TO_CLIENT : WD_SECURITY_DIRECTION_CLIENT_TO_SERVER;
        if (m->payload[WD_SECURITY_SID_BYTES + 1u] != expected)
            return -EPROTO;
        if (m->message_type != WD_SECURITY_MSG_REKEY_REQUEST)
        {
            struct wd_security_rekey_transition_wire w;
            memcpy(&w, m->payload, sizeof(w));
            uint32_t old = 0, next = 0;
            for (size_t i = 0; i < 4; ++i)
            {
                old |= (uint32_t)w.old_epoch_le[i] << (8u * i);
                next |= (uint32_t)w.next_epoch_le[i] << (8u * i);
            }
            if (old == UINT32_MAX || next != old + 1u)
                return -EPROTO;
        }
        return 0;
    }
    return wd_security_path_rekey_receive(c->path_owners[domain - 1u], m->message_type, m->payload, now);
}
static int receive_path(struct wd_security_control* c, const struct wd_tcp_message* m, uint64_t now) {
    if (c->server || !application(c) || !c->hello || !c->client_port)
        return -EPROTO;
    unsigned char sid[WD_SECURITY_SID_BYTES];
    if (wd_security_control_sid(c, sid) || CRYPTO_memcmp(sid, m->payload, sizeof(sid)))
        return -EPROTO;
    enum wd_security_udp_domain domain = (enum wd_security_udp_domain)m->payload[WD_SECURITY_SID_BYTES];
    if (!path_domain(domain))
        return -EPROTO;
    struct wd_security_path_info* p = &c->paths[domain - 1u];
    if (m->message_type == WD_SECURITY_MSG_PATH_OFFER)
    {
        struct wd_security_path_offer_wire offer;
        memcpy(&offer, m->payload, sizeof(offer));
        const uint16_t port = path_port(offer.server_port_le);
        if (c->state != WD_SECURITY_CONTROL_NEGOTIATING || p->offered || !port || path_port(offer.client_port_le) != c->client_port ||
            c->paths[2u - (unsigned int)domain].server_port == port)
            return -EPROTO;
        p->server_port = port;
        p->offered     = 1;
        p->deadline_ms = wd_security_after(now, WD_SECURITY_PATH_TIMEOUT_MS);
        return 0;
    }
    if (!p->offered || !p->proven || p->ack_seen)
        return -EPROTO;
    p->ack_seen = 1;
    /* A delayed MTU acknowledgement must not defeat conservative fallback. */
    if (p->retired || now >= p->deadline_ms || c->state != WD_SECURITY_CONTROL_NEGOTIATING)
        return domain == WD_SECURITY_UDP_DOMAIN_MTU ? 0 : -EPROTO;
    p->confirmed = 1;
    return 0;
}
int wd_security_control_queued(const struct wd_security_control* c) {
    return c && c->frame != NULL;
}
static ssize_t read_plain(void* context, void* data, size_t size) {
    struct wd_security_control* c = context;
    return wd_security_tls_read(c->socket.tls, data, size);
}
static const struct wd_tcp_transport_ops read_ops = {.read_some = read_plain};
int wd_security_control_step(struct wd_security_control* c, uint64_t now, struct wd_tcp_message* message) {
    if (!c || !message)
        return -EINVAL;
    memset(message, 0, sizeof(*message));
    if (c->state == WD_SECURITY_CONTROL_CLOSED)
        return c->error;
    uint64_t deadline = frame_deadline_ns(c);
    if (deadline && now >= deadline)
        return stop(c, -ETIMEDOUT);
    int progress = wd_security_socket_output(&c->socket, now);
    if (progress < 0)
        return stop(c, progress);
    if (c->state == WD_SECURITY_CONTROL_FAILURE_FLUSH)
    {
        return wd_security_control_pending_ciphertext(c) ? (progress ? 2 : 0) : stop(c, -EACCES);
    }
    int rc = wd_security_socket_input(&c->socket);
    if (rc < 0)
        return stop(c, rc);
    progress |= rc;
    rc = wd_security_tls_rekey_step(c->socket.tls, now / WD_NSEC_PER_MSEC);
    if (rc < 0 && rc != -EAGAIN)
        return stop(c, rc);
    if (rc > 0)
        progress = 1;
    if (c->state == WD_SECURITY_CONTROL_HANDSHAKE)
    {
        rc = wd_security_tls_handshake(c->socket.tls, now / WD_NSEC_PER_MSEC);
        if (rc == 1)
        {
            rc = c->server ? wd_security_auth_server_create(&c->auth, c->socket.tls, c->pool, wd_endpoint_bucket(&c->peer),
                                                                                                 now / WD_NSEC_PER_MSEC)
                                                                : wd_security_auth_client_create(&c->auth, c->socket.tls, c->password, c->password_size, now / WD_NSEC_PER_MSEC);
            OPENSSL_cleanse(c->password, sizeof(c->password));
            c->password_size = 0;
            if (rc)
                return stop(c, rc);
            c->state = WD_SECURITY_CONTROL_AUTHENTICATING;
            progress = 1;
        }
        else if (rc != -EAGAIN)
            return stop(c, rc < 0 ? rc : -EPROTO);
    }
    if (c->state == WD_SECURITY_CONTROL_AUTHENTICATING)
    {
        rc = wd_security_auth_step(c->auth, now / WD_NSEC_PER_MSEC);
        if (rc == 1)
        {
            c->state = WD_SECURITY_CONTROL_AUTH_READY;
            progress = 1;
        }
        else if (rc == 0)
            progress = 1;
        else if (rc == -EACCES && wd_security_auth_failure_queued(c->auth))
        {
            c->failure_deadline = wd_security_ms_ns(wd_security_auth_deadline(c->auth));
            c->state            = WD_SECURITY_CONTROL_FAILURE_FLUSH;
            progress            = 1;
        }
        else if (rc != -EAGAIN)
            return stop(c, rc);
    }
    if (application(c))
    {
        for (size_t i = 0; i < 2; ++i)
        {
            rc = wd_security_path_rekey_service(c->path_owners[i], now);
            if (rc < 0)
                return stop(c, rc);
            progress |= rc;
        }
        /* A pending TLS write has priority over reads; a pending TLS read has
         * priority over writes. The reader retains its exact destination and
         * the queued frame retains its exact input across retries. */
        if (c->frame && wd_security_tls_retry_operation(c->socket.tls) != WD_SECURITY_TLS_RETRY_READ)
        {
            ssize_t n = wd_security_tls_write(c->socket.tls, wd_buffer_const_data(c->frame) + c->frame_offset,
                                              wd_buffer_size(c->frame) - c->frame_offset);
            if (n > 0)
            {
                c->frame_offset += (size_t)n;
                progress = 1;
                if (c->frame_offset == wd_buffer_size(c->frame))
                {
                    const uint8_t* payload = wd_buffer_const_data(c->frame) + WD_TCP_HEADER_WIRE_SIZE;
                    if (c->path_frame == 1)
                    {
                        struct wd_security_path_info* p = &c->paths[payload[WD_SECURITY_SID_BYTES] - 1u];
                        if (c->frame_type == WD_SECURITY_MSG_PATH_OFFER)
                            p->offered = 1;
                        else if (!p->retired)
                            p->confirmed = 1;
                    }
                    else if (c->path_frame == 2)
                    {
                        if (c->frame_type == WD_SECURITY_MSG_REKEY_ACTIVATE)
                            wd_security_path_rekey_activated(c->path_owners[payload[WD_SECURITY_SID_BYTES] - 1u], payload);
                    }
                    else
                        note_frame(c, c->frame_type, payload, now, NULL);
                    release_frame(c);
                }
            }
            else if (n != -EAGAIN)
                return stop(c, n < 0 ? (int)n : -EPIPE);
        }
        if (c->deferred_probe_report.buffer)
        {
            struct wd_tcp_message* deferred = &c->deferred_probe_report;
            rc                              = wd_security_probe_control_check(c, deferred->message_type, deferred->payload, now, 0);
            if (rc == -EAGAIN)
            {
                wd_security_socket_arm(&c->socket, now);
                return progress ? 2 : 0;
            }
            if (rc)
                return stop(c, -EPROTO);
            *message = *deferred;
            memset(deferred, 0, sizeof(*deferred));
            note_frame(c, message->message_type, message->payload, now, message->payload);
            wd_security_socket_arm(&c->socket, now);
            return 1;
        }
        if (!(c->state == WD_SECURITY_CONTROL_NEGOTIATING && c->pause_negotiation_read && c->config) &&
            wd_security_tls_retry_operation(c->socket.tls) != WD_SECURITY_TLS_RETRY_WRITE)
        {
            const struct wd_tcp_transport stream = wd_tcp_transport_adapter(&read_ops, c);
            enum wd_tcp_reader_status     status = wd_tcp_reader_receive_transport(&c->reader, &stream, now, WD_TCP_FRAME_IDLE_TIMEOUT_NS,
                                                                                   WD_TCP_FRAME_MAX_LIFETIME_NS, message);
            if (status == WD_TCP_READER_MESSAGE)
            {
                if (message->wire_magic == WD_SECURITY_TCP_MAGIC)
                {
                    rc = message->message_type >= WD_SECURITY_MSG_REKEY_PREPARE ? receive_rekey(c, message, now / WD_NSEC_PER_MSEC)
                                                                                : receive_path(c, message, now / WD_NSEC_PER_MSEC);
                    wd_tcp_message_release(message);
                    if (rc)
                        return stop(c, rc);
                    wd_security_socket_arm(&c->socket, now);
                    return 2;
                }
                if (!allowed(c, message->message_type, message->payload_size, 0))
                {
                    wd_tcp_message_release(message);
                    return stop(c, -EPROTO);
                }
                rc = tile_control_check(c, message->message_type, message->payload, message->payload_size);
                if (rc == -ESTALE)
                {
                    wd_tcp_message_release(message);
                    return 2;
                }
                if (rc)
                {
                    wd_tcp_message_release(message);
                    return stop(c, rc);
                }
                rc = wd_security_probe_control_check(c, message->message_type, message->payload, now, 0);
                if (rc == -EAGAIN)
                {
                    wd_security_probe_control_defer(c, message->message_type);
                    c->deferred_probe_report = *message;
                    memset(message, 0, sizeof(*message));
                    wd_security_socket_arm(&c->socket, now);
                    return 2;
                }
                if (rc)
                {
                    wd_tcp_message_release(message);
                    return stop(c, -EPROTO);
                }
                note_frame(c, message->message_type, message->payload, now, message->payload);
                wd_security_socket_arm(&c->socket, now);
                return 1;
            }
            if (status != WD_TCP_READER_NEED_MORE)
                return stop(c, status == WD_TCP_READER_TIMED_OUT ? -ETIMEDOUT : status == WD_TCP_READER_PEER_CLOSED ? -EPIPE : -EPROTO);
        }
    }
    /* Arm the deadline even if the socket is not writable after SSL's
     * latest operation generated ciphertext. */
    if (c->state != WD_SECURITY_CONTROL_FAILURE_FLUSH)
    {
        rc = wd_security_tls_rekey_step(c->socket.tls, now / WD_NSEC_PER_MSEC);
        if (rc < 0 && rc != -EAGAIN)
            return stop(c, rc);
        if (rc > 0)
            progress = 1;
    }
    wd_security_socket_arm(&c->socket, now);
    return progress ? 2 : 0;
}

struct wd_security_probe_round* wd_security_control_probe_round(struct wd_security_control* c, enum wd_security_udp_domain domain) {
    return application(c) && path_domain(domain) ? &c->probes[domain - 1u] : NULL;
}
const struct wd_security_probe_round* wd_security_control_probe_round_const(const struct wd_security_control* c,
                                                                            enum wd_security_udp_domain       domain) {
    return application(c) && path_domain(domain) ? &c->probes[domain - 1u] : NULL;
}

void wd_security_control_get_metrics(const struct wd_security_control* c, struct wd_security_tcp_metrics* out) {
    if (!out)
        return;
    *out = (struct wd_security_tcp_metrics){0};
    if (c)
    {
        wd_security_socket_get_metrics(&c->socket, out);
        out->terminal_error = c->error;
    }
}

void wd_security_probe_get_metrics(const struct wd_security_control* c, enum wd_security_udp_domain domain,
                                   struct wd_security_probe_metrics* out) {
    wd_security_probe_round_get_metrics(c && path_domain(domain) ? &c->probes[domain - 1u] : NULL, out);
}
