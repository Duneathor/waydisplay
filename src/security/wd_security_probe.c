#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_config.h"
#include "wd_security_path_control.h"
#include "wd_security_probe_internal.h"
#include "wd_security_socket.h"

#include <errno.h>
#include <string.h>

#define SECURE_PAYLOAD(p) ((p) - WD_SECURITY_UDP_OVERHEAD_BYTES)
#define SECURE_MTU_MIN                                                                                                                     \
    (WD_IPV4_HEADER_BYTES + WD_UDP_HEADER_BYTES + WD_SECURITY_UDP_OVERHEAD_BYTES + WD_UDP_TILE_HEADER_MAX_SIZE + WD_MIN_PROBED_UDP_PAYLOAD)
#define VALID_MTU(m)     ((m) >= SECURE_MTU_MIN && (m) <= UINT16_MAX)
#define VALID_PAYLOAD(p) ((p) >= WD_MIN_PROBED_UDP_PAYLOAD + WD_SECURITY_UDP_OVERHEAD_BYTES && (p) <= WD_UDP_TILE_PAYLOAD_MAX)
_Static_assert(VALID_MTU(WD_NET_MTU_PROBE_JUMBO_BYTES) && VALID_MTU(WD_NET_MTU_PROBE_LARGE_BYTES) &&
                   VALID_MTU(WD_NET_MTU_PROBE_MEDIUM_BYTES) && VALID_MTU(WD_NET_MTU_PROBE_ETHERNET_BYTES) &&
                   VALID_MTU(WD_NET_MTU_PROBE_PPPOE_BYTES) && VALID_MTU(WD_NET_MTU_PROBE_TUNNEL_BYTES),
               "secure MTU candidate range");
_Static_assert(VALID_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_HIGH) && VALID_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_MEDIUM) &&
                   VALID_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_LOW) && VALID_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_FLOOR),
               "secure coarse candidate range");
static const uint16_t candidates[] = {
    WD_SECURITY_UDP_TILE_PAYLOAD_MAX,
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_JUMBO_BYTES)),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_LARGE_BYTES)),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_MEDIUM_BYTES)),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_ETHERNET_BYTES)),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_PPPOE_BYTES)),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_TUNNEL_BYTES)),
    // Both peers use the same authenticated candidate indexes. Include
    // room for the 20 extra IPv6 header bytes on common path MTUs.
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_JUMBO_BYTES) - 20u),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_LARGE_BYTES) - 20u),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_MEDIUM_BYTES) - 20u),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_ETHERNET_BYTES) - 20u),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_PPPOE_BYTES) - 20u),
    SECURE_PAYLOAD(WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_TUNNEL_BYTES) - 20u),
    SECURE_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_HIGH),
    SECURE_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_MEDIUM),
    SECURE_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_LOW),
    SECURE_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_FLOOR),
};
_Static_assert(sizeof(candidates) / sizeof(candidates[0]) < 64u, "MTU candidate bitmap");
_Static_assert(SECURE_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_FLOOR) >= WD_MIN_PROBED_UDP_PAYLOAD, "secure fallback floor");
_Static_assert(WD_THROUGHPUT_PROBE_DURATION_MS > 0 && WD_THROUGHPUT_PROBE_DURATION_MS <= UINT16_MAX, "probe duration wire range");
uint16_t wd_security_probe_mtu_payload(uint32_t mtu) {
    const uint32_t overhead = WD_IPV4_HEADER_BYTES + WD_UDP_HEADER_BYTES + WD_SECURITY_UDP_OVERHEAD_BYTES + WD_UDP_TILE_HEADER_MAX_SIZE;
    if (mtu > UINT16_MAX)
        mtu = UINT16_MAX;
    return mtu > overhead ? (uint16_t)(mtu - overhead) : 0;
}
uint16_t wd_security_probe_fallback_payload(void) {
    return SECURE_PAYLOAD(WD_NET_MTU_PROBE_PAYLOAD_FLOOR);
}
uint16_t wd_security_probe_mtu_count(void) {
    return (uint16_t)(sizeof(candidates) / sizeof(candidates[0]));
}
uint16_t wd_security_probe_mtu_candidate(uint16_t index) {
    return index < wd_security_probe_mtu_count() ? candidates[index] : 0;
}
static int mtu_round(const struct wd_security_probe_round* r) {
    return r->count != UINT8_MAX;
}
static uint64_t all_mtu(void) {
    return (UINT64_C(1) << wd_security_probe_mtu_count()) - 1u;
}
static size_t wire_size(uint16_t payload, int mtu) {
    return (size_t)payload + WD_SECURITY_UDP_OVERHEAD_BYTES + (mtu ? WD_UDP_TILE_HEADER_MAX_SIZE : WD_UDP_TILE_HEADER_MIN_SIZE);
}
uint16_t wd_security_probe_clamp_mtu(uint64_t sent_mask, uint16_t claimed) {
    uint16_t best = 0;
    for (uint16_t i = 0; i < wd_security_probe_mtu_count(); ++i)
        if ((sent_mask & (UINT64_C(1) << i)) && candidates[i] <= claimed && candidates[i] > best)
            best = candidates[i];
    return best;
}
void wd_security_probe_clamp_throughput(uint16_t payload, uint32_t sent, struct wd_throughput_probe_result_payload* report) {
    if (report->packets_received > sent)
        report->packets_received = sent;
    const size_t   packet_size = wire_size(payload, 0);
    const uint64_t max_bytes   = (uint64_t)report->packets_received * packet_size;
    if (report->bytes_received > max_bytes)
        report->bytes_received = max_bytes;
    /* Fixed-size datagrams: count only complete packets. */
    report->packets_received = (uint32_t)(report->bytes_received / packet_size);
    report->bytes_received   = (uint64_t)report->packets_received * packet_size;
}
static int report_due(const struct wd_security_probe_round* r, uint64_t now) {
    return now >= r->deadline_ns || (mtu_round(r) && r->received_mask == all_mtu());
}
uint16_t wd_security_probe_selected_payload(const struct wd_security_control* c) {
    const struct wd_security_probe_round* r = wd_security_control_probe_round_const(c, WD_SECURITY_UDP_DOMAIN_MTU);
    return r && r->reported ? r->selected : wd_security_probe_fallback_payload();
}
uint64_t wd_security_probe_selected_rate(const struct wd_security_control* c) {
    const struct wd_security_probe_round* r = wd_security_control_probe_round_const(c, WD_SECURITY_UDP_DOMAIN_MAIN);
    return r && r->reported ? r->rate : WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
}
void wd_security_probe_mtu_timing(const struct wd_security_control* c, struct wd_security_probe_timing* out) {
    if (!out)
        return;
    *out                                    = (struct wd_security_probe_timing){0};
    const struct wd_security_probe_round* r = wd_security_control_probe_round_const(c, WD_SECURITY_UDP_DOMAIN_MTU);
    if (r && r->received_mask && r->packets)
    {
        out->samples      = r->packets;
        out->mean_ns      = r->mean_ns;
        out->variance_ns2 = r->timing_m2 / r->packets;
    }
}
static int classify(uint16_t type, enum wd_security_udp_domain* domain, int* start) {
    switch (type)
    {
    case WD_MSG_MTU_PROBE_START:
        *domain = WD_SECURITY_UDP_DOMAIN_MTU;
        *start  = 1;
        return 1;
    case WD_MSG_MTU_PROBE_RESULT:
        *domain = WD_SECURITY_UDP_DOMAIN_MTU;
        *start  = 0;
        return 1;
    case WD_MSG_THROUGHPUT_PROBE_START:
        *domain = WD_SECURITY_UDP_DOMAIN_MAIN;
        *start  = 1;
        return 1;
    case WD_MSG_THROUGHPUT_PROBE_RESULT:
        *domain = WD_SECURITY_UDP_DOMAIN_MAIN;
        *start  = 0;
        return 1;
    default:
        return 0;
    }
}
int wd_security_probe_control_check(struct wd_security_control* c, uint16_t type, const void* payload, uint64_t now, int outgoing) {
    enum wd_security_udp_domain domain;
    int                         start;
    if (!classify(type, &domain, &start))
        return 0;
    struct wd_security_path_info    path;
    struct wd_security_probe_round* r = wd_security_control_probe_round(c, domain);
    if (!r || !payload || wd_security_control_state(c) != WD_SECURITY_CONTROL_NEGOTIATING ||
        wd_security_control_path_info(c, domain, &path) || !path.confirmed || !path.proven)
        return -EACCES;
    if (start)
    {
        if (r->started)
            return -EPROTO;
        const struct wd_security_probe_round* other = wd_security_control_probe_round_const(
            c, domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_DOMAIN_MTU : WD_SECURITY_UDP_DOMAIN_MAIN);
        if (other && other->started && (!other->reported || domain == WD_SECURITY_UDP_DOMAIN_MTU))
            return -EPROTO;
        uint8_t  session;
        uint64_t token;
        if (domain == WD_SECURITY_UDP_DOMAIN_MTU)
        {
            struct wd_mtu_probe_start_payload s;
            memcpy(&s, payload, sizeof(s));
            if (s.probe_count != wd_security_probe_mtu_count())
                return -EPROTO;
            session = s.session_id;
            token   = s.connection_token;
        }
        else
        {
            struct wd_throughput_probe_start_payload s;
            memcpy(&s, payload, sizeof(s));
            if (s.probe_count != UINT8_MAX || s.duration_ms != WD_THROUGHPUT_PROBE_DURATION_MS ||
                s.payload_size < WD_MIN_PROBED_UDP_PAYLOAD || s.payload_size > wd_security_probe_selected_payload(c))
                return -EPROTO;
            session = s.session_id;
            token   = s.connection_token;
        }
        if (!session || !token || (other && other->started && (session != other->session || token != other->token)))
            return -EPROTO;
        return 0;
    }
    if (!r->started || r->reported || (outgoing && (!r->finished || !report_due(r, now))))
        return -EPROTO;
    if (domain == WD_SECURITY_UDP_DOMAIN_MTU)
    {
        struct wd_mtu_probe_result_payload s;
        memcpy(&s, payload, sizeof(s));
        if (s.session_id != r->session || s.connection_token != r->token || (outgoing && s.max_udp_payload_received != r->largest))
            return -EPROTO;
    }
    else
    {
        struct wd_throughput_probe_result_payload s;
        memcpy(&s, payload, sizeof(s));
        if (s.session_id != r->session || s.connection_token != r->token || s.duration_ms != WD_THROUGHPUT_PROBE_DURATION_MS ||
            (outgoing && (s.packets_received != r->packets || s.bytes_received != r->bytes)))
            return -EPROTO;
    }
    if (!outgoing && !r->finished)
    {
        /* A report can race the final UDP completion. Stop submitting only
         * once the round could legitimately have completed; never count
         * packets submitted after the peer's report. */
        if (!r->sending || (!r->stopping && now < r->deadline_ns && now < r->report_deadline_ns && !(mtu_round(r) && r->next == r->count)))
            return -EPROTO;
        return -EAGAIN;
    }
    return 0;
}
void wd_security_probe_control_defer(struct wd_security_control* c, uint16_t type) {
    enum wd_security_udp_domain domain;
    int                         start;
    if (!classify(type, &domain, &start) || start)
        return;
    struct wd_security_probe_round* r = wd_security_control_probe_round(c, domain);
    if (r)
    {
        r->stopping = 1;
        if (!r->outstanding)
            r->finished = 1;
    }
}
void wd_security_probe_control_note(struct wd_security_control* c, uint16_t type, const void* payload, uint64_t now, void* received) {
    enum wd_security_udp_domain domain;
    int                         start;
    if (!classify(type, &domain, &start))
        return;
    struct wd_security_probe_round* r = wd_security_control_probe_round(c, domain);
    if (start)
    {
        r->started  = 1;
        r->start_ns = now;
        if (domain == WD_SECURITY_UDP_DOMAIN_MTU)
        {
            struct wd_mtu_probe_start_payload s;
            memcpy(&s, payload, sizeof(s));
            r->session     = s.session_id;
            r->token       = s.connection_token;
            r->count       = s.probe_count;
            r->deadline_ns = wd_security_after(now, WD_NET_MTU_PROBE_CLIENT_DEADLINE_NS);
        }
        else
        {
            struct wd_throughput_probe_start_payload s;
            memcpy(&s, payload, sizeof(s));
            r->session     = s.session_id;
            r->token       = s.connection_token;
            r->count       = s.probe_count;
            r->payload     = s.payload_size;
            r->deadline_ns = wd_security_after(now, ((uint64_t)s.duration_ms + WD_NET_THROUGHPUT_DEADLINE_PADDING_MS) * WD_NSEC_PER_MSEC);
        }
        r->report_deadline_ns = r->deadline_ns;
        return;
    }
    r->reported  = 1;
    r->report_ns = now;
    if (domain == WD_SECURITY_UDP_DOMAIN_MTU)
    {
        struct wd_mtu_probe_result_payload s;
        memcpy(&s, payload, sizeof(s));
        uint16_t best = 0;
        if (received)
        {
            best                       = wd_security_probe_clamp_mtu(r->sent_mask, s.max_udp_payload_received);
            s.max_udp_payload_received = best;
            memcpy(received, &s, sizeof(s));
        }
        else
            best = r->largest;
        r->selected = best ? best : wd_security_probe_fallback_payload();
        wd_security_control_path_retire(c, WD_SECURITY_UDP_DOMAIN_MTU);
    }
    else
    {
        struct wd_throughput_probe_result_payload s;
        memcpy(&s, payload, sizeof(s));
        if (received)
        {
            wd_security_probe_clamp_throughput(r->payload, r->packets, &s);
            memcpy(received, &s, sizeof(s));
        }
        uint64_t rate = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
        if (s.bytes_received)
        {
            rate = s.bytes_received * 1000u / WD_THROUGHPUT_PROBE_DURATION_MS * WD_UDP_THROUGHPUT_SAFETY_PERCENT / 100u;
            if (rate < WD_UDP_RATE_MIN_BYTES_PER_SECOND)
                rate = WD_UDP_RATE_MIN_BYTES_PER_SECOND;
            if (rate > WD_UDP_RATE_MAX_BYTES_PER_SECOND)
                rate = WD_UDP_RATE_MAX_BYTES_PER_SECOND;
        }
        r->rate = rate;
    }
}
int wd_security_probe_begin(struct wd_security_path* p, uint64_t now) {
    struct wd_security_probe_round* r = wd_security_path_probe_round(p, 1);
    if (!r || !r->started || r->sending || r->finished || r->reported)
        return -EACCES;
    if (!wd_security_path_probe_send_ready(p))
        return -EAGAIN;
    r->sending     = 1;
    r->deadline_ns = wd_security_after(now, mtu_round(r) ? WD_NET_MTU_PROBE_CLIENT_DEADLINE_NS
                                                         : (uint64_t)WD_THROUGHPUT_PROBE_DURATION_MS * WD_NSEC_PER_MSEC);
    return 0;
}
int wd_security_probe_seal(struct wd_security_path* p, uint8_t tile_size, uint64_t epoch, void* wire, size_t capacity, size_t* written,
                           struct wd_security_probe_ticket* ticket, uint64_t now) {
    if (!written)
        return -EINVAL;
    *written = 0;
    if (!ticket || ticket->owner || !wire)
        return -EINVAL;
    struct wd_security_probe_round* r = wd_security_path_probe_round(p, 1);
    if (!r || !r->sending || r->stopping || r->finished || r->reported)
        return -EACCES;
    if (now >= r->deadline_ns)
        return -ETIMEDOUT;
    const int mtu = mtu_round(r);
    if (mtu && r->next >= r->count)
        return -ENODATA;
    const uint16_t index   = r->next;
    const uint16_t payload = mtu ? candidates[index] : r->payload;
    const size_t   total   = wire_size(payload, mtu);
    if (capacity < total)
        return -ENOSPC;
    const uint16_t                    synthetic = (uint16_t)(total - WD_SECURITY_UDP_OVERHEAD_BYTES - WD_UDP_TILE_HEADER_MIN_SIZE);
    uint8_t*                          plain     = (uint8_t*)wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE;
    struct wd_udp_tile_packet_decoded h         = {.session_id        = r->session,
                                                   .connection_token  = r->token,
                                                   .content_epoch     = epoch,
                                                   .flags             = WD_UDP_TILE_FLAG_COMPRESSED,
                                                   .tile_size         = tile_size,
                                                   .tile_id           = mtu ? WD_UDP_TILE_ID_MTU_PROBE : WD_UDP_TILE_ID_THROUGHPUT_PROBE,
                                                   .tile_pkt_count    = (uint8_t)r->count,
                                                   .tile_pkt_id       = (uint8_t)index,
                                                   .payload_size      = synthetic,
                                                   .tile_payload_size = synthetic,
                                                   .tile_generation   = r->session};
    if (!wd_udp_tile_packet_encode_header(plain, total - WD_SECURITY_UDP_OVERHEAD_BYTES, &h))
        return -EINVAL;
    memset(plain + WD_UDP_TILE_HEADER_MIN_SIZE, mtu ? 0xa5 : 0x5a, synthetic);
    int rc = wd_security_path_probe_seal(p, plain, total - WD_SECURITY_UDP_OVERHEAD_BYTES, wire, capacity, written, now / WD_NSEC_PER_MSEC);
    if (rc)
        return rc;
    r->next = mtu ? (uint16_t)(index + 1u) : (uint16_t)((index + 1u) % UINT8_MAX);
    ++r->outstanding;
    *ticket = (struct wd_security_probe_ticket){.owner = p, .wire_size = *written, .index = index};
    return 0;
}
int wd_security_probe_complete(struct wd_security_probe_ticket* ticket, ssize_t sent) {
    if (!ticket || !ticket->owner)
        return -EINVAL;
    struct wd_security_probe_round* r     = wd_security_path_probe_round(ticket->owner, 1);
    const size_t                    size  = ticket->wire_size;
    const uint16_t                  index = ticket->index;
    memset(ticket, 0, sizeof(*ticket));
    if (!r || !r->outstanding)
        return -EACCES;
    --r->outstanding;
    if (r->stopping && !r->outstanding)
        r->finished = 1;
    if (sent >= 0 && (size_t)sent == size)
    {
        ++r->packets;
        r->bytes += size;
        if (mtu_round(r))
            r->sent_mask |= UINT64_C(1) << index;
    }
    return 0;
}
int wd_security_probe_finish(struct wd_security_path* p) {
    struct wd_security_probe_round* r = wd_security_path_probe_round(p, 1);
    if (!r || !r->sending)
        return -EACCES;
    r->stopping = 1;
    if (r->outstanding)
        return -EAGAIN;
    r->finished = 1;
    return 0;
}
int wd_security_probe_receive(struct wd_security_path* p, int fd, const struct wd_endpoint* source, void* wire, size_t size, uint64_t now) {
    struct wd_security_probe_round* r = wd_security_path_probe_round(p, 0);
    if (!r || !r->started || r->reported || r->finished)
        return -EACCES;
    if (now >= r->deadline_ns)
        return -ETIMEDOUT;
    size_t n  = 0;
    int    rc = wd_security_path_probe_open(p, fd, source, wire, size, &n, now / WD_NSEC_PER_MSEC);
    if (rc)
        return rc;
    struct wd_udp_tile_packet_decoded h;
    const int                         mtu = mtu_round(r);
    if (!wd_udp_tile_packet_decode((uint8_t*)wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE, n, &h) || h.session_id != r->session ||
        h.connection_token != r->token || h.tile_generation != r->session || h.flags != WD_UDP_TILE_FLAG_COMPRESSED ||
        h.tile_pkt_count != r->count || h.tile_payload_size != h.payload_size ||
        h.tile_id != (mtu ? WD_UDP_TILE_ID_MTU_PROBE : WD_UDP_TILE_ID_THROUGHPUT_PROBE))
        return -EPROTO;
    const uint16_t payload = mtu ? candidates[h.tile_pkt_id] : r->payload;
    if (size != wire_size(payload, mtu))
        return -EPROTO;
    if (mtu)
    {
        const uint64_t bit = UINT64_C(1) << h.tile_pkt_id;
        if (r->received_mask & bit)
            return -EALREADY;
        r->received_mask |= bit;
        if (payload > r->largest)
            r->largest = payload;
        uint64_t       offset  = now >= r->start_ns ? now - r->start_ns : 0;
        const uint64_t startup = WD_NET_PROBE_STARTUP_DELAY_MS * WD_NSEC_PER_MSEC;
        if (offset > startup)
            offset -= startup;
        /* Welford's algorithm, no receive vector or per-packet allocation. */
        const double delta = (double)offset - r->mean_ns;
        r->mean_ns += delta / (r->packets + 1u);
        r->timing_m2 += delta * ((double)offset - r->mean_ns);
    }
    ++r->packets;
    r->bytes += size;
    return 0;
}
int wd_security_probe_report(struct wd_security_path* p, uint64_t now, struct wd_buffer** frame) {
    if (!frame)
        return -EINVAL;
    *frame                            = NULL;
    struct wd_security_probe_round* r = wd_security_path_probe_round(p, 0);
    if (!r || !r->started || r->reported)
        return -EACCES;
    if (!report_due(r, now))
        return -EAGAIN;
    const int mtu = mtu_round(r);
    if (!mtu)
    {
        const uint64_t pps = ((uint64_t)r->packets * 1000u + WD_THROUGHPUT_PROBE_DURATION_MS - 1u) / WD_THROUGHPUT_PROBE_DURATION_MS;
        int            rc  = wd_security_path_replay_grow(p, pps);
        if (rc)
            return rc;
    }
    r->finished            = 1;
    const size_t      size = mtu ? sizeof(struct wd_mtu_probe_result_payload) : sizeof(struct wd_throughput_probe_result_payload);
    struct wd_buffer* b    = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + size);
    if (!b)
        return -ENOMEM;
    uint8_t* data = wd_buffer_data(b);
    if (!wd_tcp_frame_header_encode(data, mtu ? WD_MSG_MTU_PROBE_RESULT : WD_MSG_THROUGHPUT_PROBE_RESULT, (uint32_t)size))
    {
        wd_buffer_release(b);
        return -EPROTO;
    }
    if (mtu)
    {
        const struct wd_mtu_probe_result_payload report = {
            .session_id = r->session, .connection_token = r->token, .max_udp_payload_received = r->largest};
        memcpy(data + WD_TCP_HEADER_WIRE_SIZE, &report, sizeof(report));
    }
    else
    {
        const struct wd_throughput_probe_result_payload report = {.session_id       = r->session,
                                                                  .connection_token = r->token,
                                                                  .bytes_received   = r->bytes,
                                                                  .packets_received = r->packets,
                                                                  .duration_ms      = WD_THROUGHPUT_PROBE_DURATION_MS};
        memcpy(data + WD_TCP_HEADER_WIRE_SIZE, &report, sizeof(report));
    }
    *frame = b;
    return 0;
}
uint64_t wd_security_probe_deadline_ns(struct wd_security_path* p) {
    struct wd_security_probe_round* r = wd_security_path_probe_round(p, 1);
    if (!r)
        r = wd_security_path_probe_round(p, 0);
    return r && r->started && !r->stopping && !r->finished && !r->reported ? r->deadline_ns : 0;
}

void wd_security_probe_round_get_metrics(const struct wd_security_probe_round* r, struct wd_security_probe_metrics* out) {
    if (!out)
        return;
    *out = (struct wd_security_probe_metrics){0};
    if (!r)
        return;
    out->packets     = r->packets;
    out->wire_bytes  = r->bytes;
    out->outstanding = r->outstanding;
    out->finished    = (unsigned int)!!r->reported;
    if (r->reported)
    {
        out->duration_ns      = r->report_ns >= r->start_ns ? r->report_ns - r->start_ns : 0;
        out->selected_payload = r->selected;
        out->selected_rate    = r->rate;
    }
}
