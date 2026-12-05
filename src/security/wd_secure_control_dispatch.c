#include "wd_secure_control_dispatch.h"

#include <errno.h>
#include <limits.h>
#include <string.h>

static struct wd_security_control* current(const struct wd_secure_control_dispatch* d) {
    if (!d || !d->handle || d->handle != wd_security_session_current(d->registry))
        return NULL;
    return wd_security_session_control(d->registry, d->handle);
}
int wd_secure_control_dispatch_init(struct wd_secure_control_dispatch* d, struct wd_security_session_registry* registry,
                                    wd_security_handle handle) {
    if (!d)
        return -EINVAL;
    *d                                          = (struct wd_secure_control_dispatch){0};
    struct wd_secure_control_dispatch candidate = {registry, handle};
    if (!current(&candidate))
        return -ESTALE;
    *d = candidate;
    return 0;
}
struct pollfd wd_secure_control_dispatch_pollfd(const struct wd_secure_control_dispatch* d) {
    struct wd_security_control* c = current(d);
    return (struct pollfd){.fd = c ? wd_security_control_fd(c) : -1, .events = c ? wd_security_control_events(c) : 0};
}
uint64_t wd_secure_control_dispatch_deadline(const struct wd_secure_control_dispatch* d) {
    struct wd_security_control* c = current(d);
    return c ? wd_security_control_deadline_ns(c) : 0;
}
int wd_secure_control_dispatch_queue(const struct wd_secure_control_dispatch* d, struct wd_buffer* frame, uint64_t now) {
    struct wd_security_control* c = current(d);
    if (!c)
        return -ESTALE;
    if (!frame)
        return -EINVAL;
    int rc = wd_security_control_queue(c, frame, now);
    wd_security_session_reap(d->registry);
    return rc;
}
int wd_secure_control_dispatch_sink(void* context, uint64_t generation, struct wd_buffer* frame, uint64_t now) {
    const struct wd_secure_control_dispatch* d = context;
    if (!d || d->handle != generation)
        return -ESTALE;
    struct wd_security_control* c = current(d);
    if (!c)
        return -ESTALE;
    return frame ? wd_security_control_queue(c, frame, now) : -EINVAL;
}
int wd_secure_control_dispatch_step(const struct wd_secure_control_dispatch* d, uint64_t now, wd_secure_control_receive_fn receive,
                                    void* context) {
    if (!receive)
        return -EINVAL;
    if (!current(d))
        return -ESTALE;
    struct wd_tcp_message message = {0};
    int                   rc      = wd_security_session_step(d->registry, d->handle, now, &message);
    if (rc != 1)
        return rc;
    if (!current(d) || !wd_security_session_dispatchable(d->registry, d->handle))
    {
        wd_tcp_message_release(&message);
        return -ESTALE;
    }
    rc = receive(context, d->handle, &message);
    wd_tcp_message_release(&message);
    if (rc)
    {
        if (current(d))
            wd_security_session_retire(d->registry, d->handle);
        return rc < 0 ? rc : -EPROTO;
    }
    return 2;
}

int wd_secure_control_negotiation_init(struct wd_secure_control_negotiation* n, struct wd_security_session_registry* registry,
                                       wd_security_handle handle) {
    if (!n)
        return -EINVAL;
    *n = (struct wd_secure_control_negotiation){0};
    return wd_secure_control_dispatch_init(&n->dispatch, registry, handle);
}
void wd_secure_control_negotiation_clear(struct wd_secure_control_negotiation* n) {
    if (!n)
        return;
    wd_buffer_release(n->pending);
    *n = (struct wd_secure_control_negotiation){0};
}
static int stage(struct wd_secure_control_negotiation* n, uint16_t type, const void* payload, uint32_t size) {
    if (!n || !payload)
        return -EINVAL;
    if (n->pending)
        return -EAGAIN;
    struct wd_buffer* frame = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + size);
    if (!frame)
        return -ENOMEM;
    if (!wd_tcp_frame_header_encode(wd_buffer_data(frame), type, size))
    {
        wd_buffer_release(frame);
        return -EPROTO;
    }
    memcpy(wd_buffer_data(frame) + WD_TCP_HEADER_WIRE_SIZE, payload, size);
    n->pending = frame;
    return 0;
}
int wd_secure_control_negotiation_hello(struct wd_secure_control_negotiation* n, const struct wd_client_hello_payload* hello) {
    if (!n || !current(&n->dispatch))
        return -ESTALE;
    return stage(n, WD_MSG_CLIENT_HELLO, hello, sizeof(*hello));
}
int wd_secure_control_negotiation_ping(struct wd_secure_control_negotiation* n, const struct wd_link_probe_payload* ping) {
    if (!n || !current(&n->dispatch))
        return -ESTALE;
    if (!ping || !ping->sequence)
        return -EINVAL;
    if (n->awaiting_pong)
        return -EAGAIN;
    int rc = stage(n, WD_MSG_LINK_PROBE_PING, ping, sizeof(*ping));
    if (!rc)
        n->ping = *ping;
    return rc;
}
int wd_secure_control_negotiation_flush(struct wd_secure_control_negotiation* n, uint64_t now) {
    if (!n || !current(&n->dispatch))
        return -ESTALE;
    if (!n->pending)
        return 0;
    struct wd_tcp_header header;
    if (!wd_tcp_header_decode(wd_buffer_const_data(n->pending), &header))
        return -EPROTO;
    int rc = wd_secure_control_dispatch_queue(&n->dispatch, n->pending, now);
    if (rc == -EAGAIN)
        return 0;
    if (rc)
        return rc;
    if (header.message_type == WD_MSG_LINK_PROBE_PING)
        n->awaiting_pong = 1;
    wd_buffer_release(n->pending);
    n->pending = NULL;
    return 1;
}
int wd_secure_control_negotiation_receive(struct wd_secure_control_negotiation* n, wd_security_handle handle,
                                          const struct wd_tcp_message* message, uint64_t now, uint64_t* rtt) {
    if (!n || !message || !handle || handle != n->dispatch.handle)
        return -ESTALE;
    if (message->message_type != WD_MSG_LINK_PROBE_PING && message->message_type != WD_MSG_LINK_PROBE_PONG)
        return 0;
    if (message->payload_size != sizeof(struct wd_link_probe_payload) || !message->payload)
        return -EPROTO;
    struct wd_link_probe_payload probe;
    memcpy(&probe, message->payload, sizeof(probe));
    if (!probe.sequence)
        return -EPROTO;
    if (message->message_type == WD_MSG_LINK_PROBE_PING)
    {
        int rc = stage(n, WD_MSG_LINK_PROBE_PONG, &probe, sizeof(probe));
        return rc ? rc : 1;
    }
    if (!n->awaiting_pong || memcmp(&probe, &n->ping, sizeof(probe)) || now < probe.timestamp_ns)
        return -EPROTO;
    n->awaiting_pong = 0;
    if (rtt)
        *rtt = now - probe.timestamp_ns;
    return 1;
}

int wd_secure_control_negotiation_config(struct wd_secure_control_negotiation* n, const struct wd_server_config_payload* config) {
    if (!n || !current(&n->dispatch))
        return -ESTALE;
    if (n->awaiting_pong)
        return -EAGAIN;
    return stage(n, WD_MSG_SERVER_CONFIG, config, sizeof(*config));
}
int wd_secure_control_timeout(const struct wd_secure_control_dispatch* d, uint64_t now, int timeout_ms, int progress) {
    if (progress)
        return 0;
    uint64_t deadline = wd_secure_control_dispatch_deadline(d);
    if (!deadline)
        return timeout_ms;
    uint64_t ns    = deadline > now ? deadline - now : 0;
    uint64_t ms    = ns / WD_NSEC_PER_MSEC + (ns % WD_NSEC_PER_MSEC != 0);
    int      value = ms > INT_MAX ? INT_MAX : (int)ms;
    return timeout_ms < 0 || value < timeout_ms ? value : timeout_ms;
}
int wd_secure_control_service(struct wd_secure_control_negotiation* n, uint64_t now, wd_secure_control_receive_fn receive,
                              void* receive_context, wd_secure_control_drain_fn drain, void* drain_context) {
    if (!n || !receive)
        return -EINVAL;
    int rc = wd_secure_control_dispatch_step(&n->dispatch, now, receive, receive_context);
    if (rc < 0)
        return rc;
    int progress = rc == 2;
    rc           = wd_secure_control_negotiation_flush(n, now);
    if (rc < 0)
        goto fail;
    progress |= rc == 1;
    /* A staged negotiation frame must not be overtaken by a producer. */
    if (drain && !n->pending && !n->awaiting_pong)
    {
        rc = drain(drain_context, n->dispatch.handle, wd_secure_control_dispatch_sink, &n->dispatch, now);
        /* The drain has returned and any producer lock is released. */
        wd_security_session_reap(n->dispatch.registry);
        if (rc < 0)
            goto fail;
        if (rc > 1)
        {
            rc = -EPROTO;
            goto fail;
        }
        if (!current(&n->dispatch))
            return -ESTALE;
        progress |= rc == 1;
    }
    return progress ? 2 : 0;
fail:
    if (current(&n->dispatch))
        wd_security_session_retire(n->dispatch.registry, n->dispatch.handle);
    return rc;
}
