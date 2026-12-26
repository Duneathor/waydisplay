#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "wd_secure_admission.h"

#include "../security/wd_security_socket.h"
#include "waydisplay/wd_time.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <string.h>
#include <unistd.h>

int wd_secure_admission_init(struct wd_secure_admission* a, int listener, struct wd_security_runtime* runtime,
                             struct wd_security_session_registry* registry) {
    if (!a || !registry || !wd_security_runtime_server_profile(runtime) || !wd_security_runtime_auth_pool(runtime))
        return -EINVAL;
    int flags = fcntl(listener, F_GETFL);
    if (flags < 0)
        return -errno;
    if (!(flags & O_NONBLOCK))
        return -EINVAL;
    int       accepting = 0;
    socklen_t size      = sizeof(accepting);
    if (getsockopt(listener, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &size))
        return -errno;
    if (!accepting)
        return -EINVAL;
    memset(a, 0, sizeof(*a));
    a->runtime  = runtime;
    a->registry = registry;
    a->listener = listener;
    return 0;
}
static void retire_candidate(struct wd_secure_admission* a, struct wd_secure_admission_slot* slot) {
    if (slot->handle)
        wd_security_session_retire(a->registry, slot->handle);
    *slot = (struct wd_secure_admission_slot){0};
}
void wd_secure_admission_clear(struct wd_secure_admission* a) {
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        retire_candidate(a, &a->slots[i]);
    a->retry_ns = 0;
    a->progress = false;
}
static struct pollfd candidate_pollfd(const struct wd_secure_admission* a, const struct wd_secure_admission_slot* slot) {
    if (slot->channel <= WD_SECURITY_CHANNEL_CONTROL)
    {
        struct wd_security_control* c = wd_security_session_control(a->registry, slot->handle);
        return (struct pollfd){.fd = wd_security_control_fd(c), .events = wd_security_control_events(c)};
    }
    struct wd_security_auxiliary* aux = wd_security_session_auxiliary(a->registry, slot->handle);
    return (struct pollfd){.fd = wd_security_auxiliary_fd(aux), .events = wd_security_auxiliary_events(aux)};
}
nfds_t wd_secure_admission_pollfds(const struct wd_secure_admission* a, uint64_t now, struct pollfd p[WD_SECURE_ADMISSION_POLL_CAPACITY]) {
    p[0]     = (struct pollfd){.fd = now >= a->retry_ns ? a->listener : -1, .events = POLLIN};
    p[1]     = (struct pollfd){.fd = wd_security_auth_pool_fd(wd_security_runtime_auth_pool(a->runtime)), .events = POLLIN};
    nfds_t n = 2;
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
    {
        const struct wd_secure_admission_slot* slot = &a->slots[i];
        if (slot->handle)
            p[n++] = candidate_pollfd(a, slot);
    }
    return n;
}
static int limit(int timeout, uint64_t now, uint64_t deadline) {
    if (!deadline)
        return timeout;
    uint64_t ns    = deadline > now ? deadline - now : 0;
    uint64_t ms    = ns / WD_NSEC_PER_MSEC + (ns % WD_NSEC_PER_MSEC != 0);
    int      value = ms > INT_MAX ? INT_MAX : (int)ms;
    return timeout < 0 || value < timeout ? value : timeout;
}
static uint64_t candidate_deadline(const struct wd_secure_admission* a, const struct wd_secure_admission_slot* slot) {
    if (slot->channel <= WD_SECURITY_CHANNEL_CONTROL)
        return wd_security_control_deadline_ns(wd_security_session_control(a->registry, slot->handle));
    return wd_security_auxiliary_deadline_ns(wd_security_session_auxiliary(a->registry, slot->handle));
}
int wd_secure_admission_timeout(const struct wd_secure_admission* a, uint64_t now, int timeout) {
    if (a->progress)
        return 0;
    if (a->retry_ns > now)
        timeout = limit(timeout, now, a->retry_ns);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (a->slots[i].handle)
            timeout = limit(timeout, now, candidate_deadline(a, &a->slots[i]));
    return timeout;
}
static void accept_batch(struct wd_secure_admission* a, uint64_t now) {
    for (size_t j = 0; j < WD_NET_ADMISSION_ACCEPT_BUDGET; ++j)
    {
        struct wd_endpoint peer = {0};
        socklen_t          len  = sizeof(peer);
        int                fd   = accept4(a->listener, (struct sockaddr*)&peer, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
        {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno != EAGAIN)
                a->retry_ns = wd_security_after(now, WD_NET_ADMISSION_ACCEPT_RETRY_NS);
            break;
        }
        struct wd_secure_admission_slot* free_slot = NULL;
        size_t                           count     = 0;
        for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        {
            struct wd_secure_admission_slot* slot = &a->slots[i];
            if (!slot->handle)
                free_slot = slot;
            else if (slot->source == wd_endpoint_bucket(&peer))
                ++count;
        }
        if (!wd_endpoint_valid(&peer, len) || !free_slot || count >= WD_SECURITY_PENDING_PER_SOURCE)
        {
            close(fd);
            continue;
        }
        struct wd_security_control* c = NULL;
        if (wd_security_control_accept(&c, fd, wd_security_runtime_backend(a->runtime), wd_security_runtime_server_profile(a->runtime),
                                       wd_security_runtime_auth_pool(a->runtime), now))
        {
            close(fd);
            continue;
        }
        wd_security_handle handle = 0;
        if (wd_security_session_track_control(a->registry, c, &handle))
        {
            wd_security_control_destroy(c);
            continue;
        }
        *free_slot = (struct wd_secure_admission_slot){
            .handle = handle,
            .parent = wd_security_session_current(a->registry),
            .source = wd_endpoint_bucket(&peer),
        };
        a->progress = true;
    }
}
static int route_candidate(struct wd_secure_admission* a, struct wd_secure_admission_slot* slot, uint64_t now) {
    struct wd_security_control* c  = wd_security_session_control(a->registry, slot->handle);
    int                         rc = wd_security_control_route(c, now, &slot->channel);
    if (rc < 0 || slot->channel <= WD_SECURITY_CHANNEL_CONTROL)
        return rc;
    if (!slot->parent || slot->parent != wd_security_session_current(a->registry))
        return -ESTALE;
    struct wd_security_control*   parent = wd_security_session_control(a->registry, slot->parent);
    struct wd_security_auxiliary* aux    = NULL;
    rc                                   = wd_security_control_take_auxiliary(c, &aux, parent);
    if (rc)
        return rc;
    wd_security_session_retire(a->registry, slot->handle);
    slot->handle = 0;
    rc           = wd_security_session_track_auxiliary(a->registry, slot->parent, aux, &slot->handle);
    if (rc)
        wd_security_auxiliary_destroy(aux);
    return rc ? rc : 2;
}
static int service_candidate(struct wd_secure_admission* a, struct wd_secure_admission_slot* slot, uint64_t now) {
    if (!slot->channel)
        return route_candidate(a, slot, now);
    const bool            control = slot->channel == WD_SECURITY_CHANNEL_CONTROL;
    struct wd_tcp_message m;
    int                   rc = wd_security_session_step(a->registry, slot->handle, now, &m);
    if (rc == 1)
    {
        wd_tcp_message_release(&m);
        return -EPROTO;
    }
    if (rc < 0)
        return rc;
    const bool ready =
        control ? wd_security_control_state(wd_security_session_control(a->registry, slot->handle)) == WD_SECURITY_CONTROL_AUTH_READY
                : wd_security_auxiliary_state(wd_security_session_auxiliary(a->registry, slot->handle)) == WD_SECURITY_AUX_CANDIDATE;
    if (!ready)
        return rc;
    rc = wd_security_session_commit(a->registry, slot->handle, now);
    if (rc)
        return rc;
    *slot = (struct wd_secure_admission_slot){0};
    return 2;
}
int wd_secure_admission_service(struct wd_secure_admission* a, const struct pollfd* p, uint64_t now) {
    a->progress = false;
    if (p && ((p[0].revents | p[1].revents) & (POLLERR | POLLHUP | POLLNVAL)))
        return -EIO;
    if (p && (p[1].revents & POLLIN))
        wd_security_auth_pool_drain(wd_security_runtime_auth_pool(a->runtime));
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
    {
        struct wd_secure_admission_slot* slot = &a->slots[i];
        if (!slot->handle)
            continue;
        int rc = service_candidate(a, slot, now);
        if (rc < 0)
            retire_candidate(a, slot);
        else if (rc == 2)
            a->progress = true;
    }
    if (p && (p[0].revents & POLLIN) && now >= a->retry_ns)
        accept_batch(a, now);
    return 0;
}

int wd_secure_server_loop_init(struct wd_secure_server_loop* loop, int listener, struct wd_security_runtime* runtime,
                               struct wd_security_session_registry* registry) {
    if (!loop)
        return -EINVAL;
    memset(loop, 0, sizeof(*loop));
    return wd_secure_admission_init(&loop->admission, listener, runtime, registry);
}
void wd_secure_server_loop_clear(struct wd_secure_server_loop* loop) {
    if (!loop || !loop->admission.registry)
        return;
    wd_secure_control_negotiation_clear(&loop->control);
    wd_secure_admission_clear(&loop->admission);
    memset(loop, 0, sizeof(*loop));
}
static int sync_control(struct wd_secure_server_loop* loop, wd_secure_server_generation_fn generation, void* context) {
    struct wd_security_session_registry* r = loop->admission.registry;
    wd_security_handle                   h = wd_security_session_current(r);
    if (h == loop->control.dispatch.handle)
        return 0;
    wd_secure_control_negotiation_clear(&loop->control);
    if (!h)
        return generation(context, 0);
    int rc = wd_secure_control_negotiation_init(&loop->control, r, h);
    if (!rc)
        rc = generation(context, h);
    if (rc)
    {
        wd_security_session_retire(r, h);
        wd_secure_control_negotiation_clear(&loop->control);
        return generation(context, 0);
    }
    loop->progress = 1;
    return 0;
}
int wd_secure_server_loop_turn(struct wd_secure_server_loop* loop, int wake_fd, int timeout_ms, short* wake_events,
                               wd_secure_server_generation_fn generation, wd_secure_control_receive_fn receive,
                               wd_secure_control_drain_fn drain, void* context) {
    if (!loop || !loop->admission.registry || !generation || !receive || !wake_events)
        return -EINVAL;
    *wake_events = 0;
    struct pollfd p[WD_SECURE_ADMISSION_POLL_CAPACITY + 2];
    uint64_t      now       = wd_now_ns();
    nfds_t        n         = wd_secure_admission_pollfds(&loop->admission, now, p);
    p[n++]                  = wd_secure_control_dispatch_pollfd(&loop->control.dispatch);
    const nfds_t wake_index = n;
    p[n++]                  = (struct pollfd){.fd = wake_fd, .events = POLLIN};
    timeout_ms              = wd_secure_admission_timeout(&loop->admission, now, timeout_ms);
    timeout_ms =
        wd_secure_control_timeout(&loop->control.dispatch, now, timeout_ms,
                                  loop->progress || wd_security_session_current(loop->admission.registry) != loop->control.dispatch.handle);
    if (poll(p, n, timeout_ms) < 0)
        return errno == EINTR ? 0 : -errno;
    *wake_events = p[wake_index].revents;
    /* A stop wake must be handled before further application dispatch. */
    if (*wake_events)
    {
        loop->progress = 1;
        return 0;
    }
    /* Admission can replace the control. Do not use the old poll descriptor
     * or any borrowed owner after this call. */
    int rc = wd_secure_admission_service(&loop->admission, p, wd_now_ns());
    if (rc)
        return rc;
    rc = sync_control(loop, generation, context);
    if (rc)
        return rc;
    loop->progress = 0;
    if (loop->control.dispatch.handle)
    {
        rc = wd_secure_control_service(&loop->control, wd_now_ns(), receive, context, drain, context);
        if (rc < 0)
        {
            wd_security_session_retire(loop->admission.registry, loop->control.dispatch.handle);
            return sync_control(loop, generation, context);
        }
        loop->progress = rc == 2;
    }
    return 0;
}
