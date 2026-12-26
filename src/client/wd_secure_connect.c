#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "wd_secure_connect.h"

#include "../security/wd_security_credentials.h"
#include "../security/wd_security_memory.h"
#include "../security/wd_security_socket.h"
#include "waydisplay/wd_time.h"

#include <errno.h>
#include <limits.h>
#include <netinet/tcp.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <unistd.h>

struct wd_secure_connect {
    struct wd_security_runtime*          runtime;
    struct wd_security_session_registry* registry;
    wd_security_handle                   handle;
    int                                  fd, result;
    uint64_t                             deadline;
    unsigned char*                       password;
    size_t                               length;
};
static void clear_password(struct wd_secure_connect* a) {
    wd_security_secret_free(a->password, WD_SECURITY_PASSWORD_MAX_BYTES);
    a->password = NULL;
    a->length   = 0;
}
static int fail(struct wd_secure_connect* a, int rc) {
    if (a->fd >= 0)
    {
        close(a->fd);
        a->fd = -1;
    }
    clear_password(a);
    if (a->handle && a->result != 1)
        wd_security_session_retire(a->registry, a->handle);
    a->handle = 0;
    a->result = rc;
    return rc;
}
void wd_secure_connect_destroy(struct wd_secure_connect* a) {
    if (!a)
        return;
    if (a->result != 1)
        fail(a, -ECANCELED);
    free(a);
}
int wd_secure_password_fd(void* context, unsigned char* password, size_t capacity, size_t* length) {
    if (!context || !password || !length || !capacity)
        return -EINVAL;
    *length = 0;
    int fd  = *(const int*)context;
    if (fd < 0 || isatty(fd))
        return -EINVAL;
    size_t n  = 0;
    int    rc = 0;
    for (;;)
    {
        unsigned char byte = 0;
        ssize_t       got  = read(fd, &byte, 1);
        if (got < 0)
            rc = -errno;
        else if (got && (n == capacity || !byte))
            rc = -EINVAL;
        else if (got)
            password[n++] = byte;
        OPENSSL_cleanse(&byte, sizeof(byte));
        if (rc || !got)
            break;
    }
    if (!rc && !wd_security_password_valid(password, n))
        rc = -EINVAL;
    if (rc)
        OPENSSL_cleanse(password, capacity);
    else
        *length = n;
    return rc;
}
int wd_secure_connect_start(struct wd_secure_connect** out, struct wd_security_runtime* runtime,
                            struct wd_security_session_registry* registry, const struct wd_endpoint* peer, wd_secure_password_fn password,
                            void* context) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!registry || !password || !wd_security_runtime_client_matches(runtime, peer))
        return -EINVAL;
    struct wd_secure_connect* a = calloc(1, sizeof(*a));
    if (!a)
        return -ENOMEM;
    a->fd       = -1;
    a->runtime  = runtime;
    a->registry = registry;
    a->password = wd_security_secret_alloc(WD_SECURITY_PASSWORD_MAX_BYTES);
    int rc      = a->password ? password(context, a->password, WD_SECURITY_PASSWORD_MAX_BYTES, &a->length) : -ENOMEM;
    if (rc > 0)
        rc = -EINVAL;
    if (!rc && !wd_security_password_valid(a->password, a->length))
        rc = -EINVAL;
    if (rc)
        goto error;
    a->deadline = wd_security_after(wd_now_ns(), wd_security_ms_ns(WD_SECURITY_CONNECT_TIMEOUT_MS));
    a->fd       = socket(peer->sin_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (a->fd < 0)
    {
        rc = -errno;
        goto error;
    }
    int yes = 1;
    if (setsockopt(a->fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) < 0)
    {
        rc = -errno;
        goto error;
    }
    if (connect(a->fd, (const struct sockaddr*)peer, wd_endpoint_len(peer)) < 0 && errno != EINPROGRESS)
    {
        rc = -errno;
        goto error;
    }
    *out = a;
    return 0;
error:
    fail(a, rc);
    free(a);
    return rc;
}
struct pollfd wd_secure_connect_pollfd(const struct wd_secure_connect* a) {
    struct pollfd p = {.fd = -1};
    if (!a || a->result)
        return p;
    if (a->fd >= 0)
    {
        p.fd     = a->fd;
        p.events = POLLOUT;
    }
    else
    {
        struct wd_security_control* c = wd_security_session_control(a->registry, a->handle);
        p.fd                          = wd_security_control_fd(c);
        p.events                      = wd_security_control_events(c);
    }
    return p;
}
uint64_t wd_secure_connect_deadline(const struct wd_secure_connect* a) {
    if (!a || a->result)
        return 0;
    if (a->fd >= 0)
        return a->deadline;
    return wd_security_control_deadline_ns(wd_security_session_control(a->registry, a->handle));
}
wd_security_handle wd_secure_connect_handle(const struct wd_secure_connect* a) {
    return a && a->result == 1 ? a->handle : 0;
}
int wd_secure_connect_step(struct wd_secure_connect* a, short revents, uint64_t now) {
    if (!a)
        return -EINVAL;
    if (a->result)
        return a->result;
    uint64_t deadline = wd_secure_connect_deadline(a);
    if (deadline && now >= deadline)
        return fail(a, -ETIMEDOUT);
    if (a->fd >= 0)
    {
        if (!revents)
            return 0;
        if (revents & POLLNVAL)
            return fail(a, -EBADF);
        int       error = 0;
        socklen_t n     = sizeof(error);
        if (getsockopt(a->fd, SOL_SOCKET, SO_ERROR, &error, &n) < 0)
            return fail(a, -errno);
        if (error)
            return fail(a, -error);
        if (!(revents & POLLOUT) || (revents & (POLLERR | POLLHUP)))
            return fail(a, -ECONNRESET);
        struct wd_security_control* c = NULL;
        int rc = wd_security_control_connect(&c, a->fd, wd_security_runtime_backend(a->runtime), wd_security_runtime_client_pin(a->runtime),
                                             a->password, a->length, now);
        clear_password(a);
        if (rc)
            return fail(a, rc);
        a->fd = -1;
        rc    = wd_security_session_track_control(a->registry, c, &a->handle);
        if (rc)
        {
            wd_security_control_destroy(c);
            return fail(a, rc);
        }
    }
    struct wd_tcp_message m;
    int                   rc = wd_security_session_step(a->registry, a->handle, now, &m);
    if (rc < 0)
        return fail(a, rc);
    if (rc == 1)
    {
        wd_tcp_message_release(&m);
        return fail(a, -EPROTO);
    }
    struct wd_security_control* c = wd_security_session_control(a->registry, a->handle);
    if (wd_security_control_state(c) == WD_SECURITY_CONTROL_AUTH_READY)
    {
        rc = wd_security_session_commit(a->registry, a->handle, now);
        if (rc)
            return fail(a, rc);
        return a->result = 1;
    }
    return rc;
}

int wd_secure_connect_turn(struct wd_secure_connect* a, int wake_fd, int timeout_ms, int progress, short* wake_events) {
    if (!a || !wake_events)
        return -EINVAL;
    *wake_events = 0;
    if (a->result)
        return a->result;
    struct pollfd p[] = {wd_secure_connect_pollfd(a), {.fd = wake_fd, .events = POLLIN}};
    if (p[0].fd < 0)
        return fail(a, -ESTALE);
    uint64_t now = wd_now_ns(), deadline = wd_secure_connect_deadline(a);
    if (progress == 2)
        timeout_ms = 0;
    if (deadline)
    {
        uint64_t ns    = deadline > now ? deadline - now : 0;
        uint64_t ms    = ns / WD_NSEC_PER_MSEC + (ns % WD_NSEC_PER_MSEC != 0);
        int      limit = ms > INT_MAX ? INT_MAX : (int)ms;
        if (timeout_ms < 0 || limit < timeout_ms)
            timeout_ms = limit;
    }
    if (poll(p, 2, timeout_ms) < 0)
        return errno == EINTR ? 2 : fail(a, -errno);
    *wake_events = p[1].revents;
    now          = wd_now_ns();
    if (deadline && now >= deadline)
        return fail(a, -ETIMEDOUT);
    /* Let the caller handle cancellation before promoting a candidate. */
    if (*wake_events)
        return 2;
    return wd_secure_connect_step(a, p[0].revents, now);
}
