#include "wd_security_rekey.h"

#ifdef _WIN32
static uint64_t wd_security_after(uint64_t now, uint64_t duration) {
    return now > UINT64_MAX - duration ? UINT64_MAX : now + duration;
}
static uint64_t wd_security_earlier(uint64_t a, uint64_t b) {
    return !a || (b && b < a) ? b : a;
}
#else
#include "wd_security_socket.h"
#endif

#include <errno.h>
#include <string.h>

int wd_security_rekey_init(struct wd_security_rekey* r, struct wd_security_keys* keys, enum wd_security_udp_domain domain,
                           enum wd_security_direction direction, enum wd_security_udp_operation op, uint64_t now) {
    memset(r, 0, sizeof(*r));
    r->keys      = keys;
    r->domain    = domain;
    r->direction = direction;
    r->operation = op;
    return wd_security_udp_create(&r->current, keys, domain, op, now);
}
static void collect(struct wd_security_udp_metrics* total, const struct wd_security_udp* epoch) {
    struct wd_security_udp_metrics metrics;
    wd_security_udp_get_metrics(epoch, &metrics);
    wd_security_udp_metrics_add(total, &metrics);
}
static void retire(struct wd_security_rekey* r, struct wd_security_udp** epoch) {
    collect(&r->metrics.total, *epoch);
    wd_security_udp_destroy(*epoch);
    *epoch = NULL;
}
void wd_security_rekey_clear(struct wd_security_rekey* r) {
    retire(r, &r->current);
    retire(r, &r->prepared);
    retire(r, &r->previous);
    struct wd_security_udp_direction_metrics metrics = r->metrics;
    memset(r, 0, sizeof(*r));
    r->metrics = metrics;
}
void wd_security_rekey_get_metrics(const struct wd_security_rekey* r, struct wd_security_udp_direction_metrics* out) {
    *out = r->metrics;
    collect(&out->total, r->current);
    collect(&out->total, r->prepared);
    collect(&out->total, r->previous);
}
static void retire_previous(struct wd_security_rekey* r, uint64_t now) {
    if (r->previous && (now >= r->previous_until || wd_security_udp_budget(r->previous, now) == WD_SECURITY_UDP_BUDGET_HARD))
    {
        retire(r, &r->previous);
        r->previous_until = 0;
    }
}
uint64_t wd_security_rekey_deadline(const struct wd_security_rekey* r) {
    if (!r->current)
        return 0;
    return wd_security_earlier(r->previous_until, r->deadline ? r->deadline : wd_security_udp_soft_deadline(r->current));
}
static int start(struct wd_security_rekey* r, uint64_t now) {
    if (r->epoch == UINT32_MAX)
        return -EOVERFLOW;
    r->target     = r->epoch + 1u;
    r->started_ms = now;
    r->deadline   = wd_security_after(now, WD_SECURITY_UDP_REKEY_TIMEOUT_MS);
    return 0;
}
static int install(struct wd_security_rekey* r, uint64_t now) {
    int rc = wd_security_udp_install(&r->prepared, r->keys, r->domain, r->operation, r->target, now);
    if (!rc && r->operation == WD_SECURITY_UDP_OPEN)
        rc = wd_security_udp_replay_reserve(r->prepared, wd_security_udp_replay_capacity(r->current));
    return rc;
}
static void promote(struct wd_security_rekey* r, uint64_t now) {
    retire(r, &r->previous);
    r->previous_until = 0;
    if (r->operation == WD_SECURITY_UDP_OPEN)
    {
        r->previous       = r->current;
        r->previous_until = wd_security_after(now, WD_SECURITY_UDP_PREVIOUS_EPOCH_GRACE_MS);
    }
    else
        retire(r, &r->current);
    r->current               = r->prepared;
    r->prepared              = NULL;
    r->epoch                 = r->target;
    r->metrics.current_epoch = r->epoch;
    ++r->metrics.rotations;
    r->metrics.last_promotion_ms = now >= r->started_ms ? now - r->started_ms : 0;
}
static void complete(struct wd_security_rekey* r) {
    r->deadline          = 0;
    r->target            = 0;
    r->requested         = 0;
    r->force             = 0;
    r->pending           = 0;
    r->activation_queued = 0;
}
int wd_security_rekey_service(struct wd_security_rekey* r, uint64_t now) {
    if (!r->current)
        return 0;
    retire_previous(r, now);
    if (r->deadline && now >= r->deadline)
        return -ETIMEDOUT;
    if (!r->deadline && (r->force || wd_security_udp_budget(r->current, now) != WD_SECURITY_UDP_BUDGET_OK))
    {
        int rc = start(r, now);
        if (rc)
            return rc;
        if (r->operation == WD_SECURITY_UDP_SEAL)
            r->pending = WD_SECURITY_MSG_REKEY_PREPARE;
        else
            r->pending = WD_SECURITY_MSG_REKEY_REQUEST;
    }
    return r->pending;
}
void wd_security_rekey_sent(struct wd_security_rekey* r, uint16_t type) {
    r->pending = 0;
    if (type == WD_SECURITY_MSG_REKEY_REQUEST)
        r->requested = 1;
    if (type == WD_SECURITY_MSG_REKEY_ACTIVATE)
        r->activation_queued = 1;
}
void wd_security_rekey_activated(struct wd_security_rekey* r) {
    if (r->activation_queued)
        complete(r);
}
static int completed(const struct wd_security_rekey* r, uint32_t next) {
    return next && next <= r->epoch && r->epoch - next <= 1u;
}
int wd_security_rekey_receive(struct wd_security_rekey* r, uint16_t type, uint32_t old, uint32_t next, uint64_t now) {
    if (!r->current)
        return -EACCES;
    if (r->deadline && now >= r->deadline)
        return -ETIMEDOUT;
    if (type == WD_SECURITY_MSG_REKEY_REQUEST)
    {
        if (r->operation != WD_SECURITY_UDP_SEAL)
            return -EPROTO;
        if (old == r->epoch)
        {
            if (!r->deadline)
                r->force = 1;
            return 0;
        }
        /* A request can cross an independently initiated transition. */
        return r->epoch && old == r->epoch - 1u ? 0 : -EPROTO;
    }
    if (old == UINT32_MAX || next != old + 1u)
        return -EPROTO;
    if (r->operation == WD_SECURITY_UDP_SEAL)
    {
        if (type != WD_SECURITY_MSG_REKEY_READY)
            return -EPROTO;
        if (completed(r, next))
            return 0;
        if (!r->deadline || r->pending || old != r->epoch || next != r->target)
            return -EPROTO;
        int rc = install(r, now);
        if (rc)
            return rc;
        promote(r, now);
        r->pending = WD_SECURITY_MSG_REKEY_ACTIVATE;
        return 0;
    }
    if (type == WD_SECURITY_MSG_REKEY_PREPARE)
    {
        if (r->deadline && next == r->target && next == r->epoch)
        {
            r->pending = WD_SECURITY_MSG_REKEY_READY;
            return 0;
        }
        if (old != r->epoch)
            return -EPROTO;
        if (r->prepared)
        {
            if (next != r->target)
                return -EPROTO;
            r->pending = WD_SECURITY_MSG_REKEY_READY;
            return 0;
        }
        if (r->deadline && (r->target != next || (!r->requested && r->pending != WD_SECURITY_MSG_REKEY_REQUEST)))
            return -EPROTO;
        if (!r->deadline)
        {
            int rc = start(r, now);
            if (rc)
                return rc;
        }
        int rc = install(r, now);
        if (rc)
            return rc;
        r->pending = WD_SECURITY_MSG_REKEY_READY;
        return 0;
    }
    if (type != WD_SECURITY_MSG_REKEY_ACTIVATE)
        return -EPROTO;
    if (r->deadline && next == r->target && (r->epoch == next || r->pending != WD_SECURITY_MSG_REKEY_READY))
    {
        if (r->prepared && old == r->epoch)
            promote(r, now);
        else if (r->epoch != next)
            return -EPROTO;
        complete(r);
        return 0;
    }
    return completed(r, next) ? 0 : -EPROTO;
}
int wd_security_rekey_open(struct wd_security_rekey* r, unsigned int allowed, const void* wire, size_t size, void* plain, size_t capacity,
                           size_t* written, struct wd_security_udp_packet* packet, uint64_t now) {
    if (!written || !packet)
        return -EINVAL;
    *written = 0;
    memset(packet, 0, sizeof(*packet));
    if (!r->current)
        return -EACCES;
    if (r->deadline && now >= r->deadline)
        return -ETIMEDOUT;
    retire_previous(r, now);
    struct wd_security_udp_packet meta;
    int                           rc = wd_security_udp_peek(wire, size, &meta);
    if (rc)
    {
        ++r->metrics.total.invalid_drops;
        return rc;
    }
    struct wd_security_udp* selected = NULL;
    if (meta.epoch == r->epoch)
        selected = r->current;
    else if (r->prepared && meta.epoch == r->target && r->pending != WD_SECURITY_MSG_REKEY_READY)
        selected = r->prepared;
    else if (r->previous && meta.epoch == r->epoch - 1u)
        selected = r->previous;
    if (!selected)
    {
        ++r->metrics.epoch_drops;
        return -EACCES;
    }
    rc = wd_security_udp_open(selected, allowed, wire, size, plain, capacity, written, packet, now);
    if (!rc && selected == r->prepared)
        promote(r, now);
    return rc;
}
int wd_security_rekey_grow(struct wd_security_rekey* r, uint64_t rate) {
    int rc = wd_security_udp_replay_grow(r->current, rate);
    if (!rc && r->prepared)
        rc = wd_security_udp_replay_grow(r->prepared, rate);
    if (!rc && r->previous)
        rc = wd_security_udp_replay_grow(r->previous, rate);
    return rc;
}
