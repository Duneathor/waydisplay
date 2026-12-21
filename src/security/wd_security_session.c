#include "wd_security_session.h"

#include "waydisplay/wd_config.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct entry {
    wd_security_handle             handle;
    enum wd_security_owner_kind    kind;
    enum wd_security_channel_class channel;
    union {
        struct wd_security_control*   control;
        struct wd_security_auxiliary* auxiliary;
        struct wd_security_path*      path;
    } object;
};
struct wd_security_session_registry {
    struct entry                       control;
    struct entry                       auxiliary[WD_SECURITY_CHANNEL_AUDIO - WD_SECURITY_CHANNEL_INPUT + 1];
    struct entry                       paths[2];
    struct entry                       pending[WD_SECURITY_PENDING_CONNECTIONS];
    wd_security_handle                 next, committed;
    uint64_t                           identity;
    struct wd_security_session_metrics metrics;
    wd_security_retired_fn             retired;
    void*                              context;
};
/* Allocated once per registry, not in the packet/completion path. */
static _Atomic uint64_t registry_serial;
static int              auxiliary_class(enum wd_security_channel_class ch) {
    return ch >= WD_SECURITY_CHANNEL_INPUT && ch <= WD_SECURITY_CHANNEL_AUDIO;
}
static int domain_valid(enum wd_security_udp_domain d) {
    return d == WD_SECURITY_UDP_DOMAIN_MAIN || d == WD_SECURITY_UDP_DOMAIN_MTU;
}
static const struct entry* find(const struct wd_security_session_registry* r, wd_security_handle h) {
    if (!r || !h)
        return NULL;
    if (r->control.handle == h)
        return &r->control;
    for (size_t i = 0; i < sizeof(r->auxiliary) / sizeof(r->auxiliary[0]); ++i)
        if (r->auxiliary[i].handle == h)
            return &r->auxiliary[i];
    for (size_t i = 0; i < 2; ++i)
        if (r->paths[i].handle == h)
            return &r->paths[i];
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (r->pending[i].handle == h)
            return &r->pending[i];
    return NULL;
}
static struct entry* pending(struct wd_security_session_registry* r, wd_security_handle h) {
    if (r && h)
        for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
            if (r->pending[i].handle == h)
                return &r->pending[i];
    return NULL;
}
static struct entry* free_pending(struct wd_security_session_registry* r) {
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (!r->pending[i].handle)
            return &r->pending[i];
    return NULL;
}
static int allocate(struct wd_security_session_registry* r, struct entry* slot, struct entry e, wd_security_handle* h) {
    if (!slot)
    {
        ++r->metrics.capacity_rejections;
        return -ENOSPC;
    }
    if (r->next == UINT64_MAX)
        return -EOVERFLOW;
    e.handle = ++r->next;
    *slot    = e;
    *h       = e.handle;
    return 0;
}
int wd_security_session_registry_create(struct wd_security_session_registry** out, wd_security_retired_fn retired, void* context) {
    if (!out)
        return -EINVAL;
    *out                                   = NULL;
    struct wd_security_session_registry* r = calloc(1, sizeof(*r));
    if (!r)
        return -ENOMEM;
    uint64_t id = atomic_load_explicit(&registry_serial, memory_order_relaxed);
    do
    {
        if (id == UINT64_MAX)
        {
            free(r);
            return -EOVERFLOW;
        }
    } while (!atomic_compare_exchange_weak_explicit(&registry_serial, &id, id + 1u, memory_order_relaxed, memory_order_relaxed));
    r->identity = id + 1u;
    r->retired  = retired;
    r->context  = context;
    *out        = r;
    return 0;
}
/* Detach before callback or destruction. Callbacks cannot reenter. */
static void drop(struct wd_security_session_registry* r, struct entry* e, int committed) {
    if (!e->handle)
        return;
    struct entry old = *e;
    memset(e, 0, sizeof(*e));
    if (committed)
        ++r->metrics.committed_retirements;
    else
        ++r->metrics.pending_retirements;
    switch (old.kind)
    {
    case WD_SECURITY_OWNER_CONTROL:
        wd_security_control_destroy(old.object.control);
        break;
    case WD_SECURITY_OWNER_AUXILIARY:
        wd_security_auxiliary_destroy(old.object.auxiliary);
        break;
    case WD_SECURITY_OWNER_PATH:
        wd_security_path_destroy(old.object.path);
        break;
    }
    if (r->retired)
        r->retired(r->context, old.handle, old.kind, old.channel, committed);
}
static void retire_current(struct wd_security_session_registry* r) {
    if (!r->control.handle)
        return;
    /* Revoke keys first, then destroy every dependent owner before control. */
    wd_security_control_close(r->control.object.control);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (r->pending[i].kind == WD_SECURITY_OWNER_AUXILIARY)
            drop(r, &r->pending[i], 0);
    for (size_t i = 0; i < sizeof(r->auxiliary) / sizeof(r->auxiliary[0]); ++i)
        drop(r, &r->auxiliary[i], 1);
    for (size_t i = 0; i < 2; ++i)
        drop(r, &r->paths[i], 1);
    drop(r, &r->control, 1);
}
void wd_security_session_registry_destroy(struct wd_security_session_registry* r) {
    if (!r)
        return;
    retire_current(r);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        drop(r, &r->pending[i], 0);
    OPENSSL_cleanse(r, sizeof(*r));
    free(r);
}
int wd_security_session_track_control(struct wd_security_session_registry* r, struct wd_security_control* c, wd_security_handle* h) {
    if (!h)
        return -EINVAL;
    *h = 0;
    if (!r || !c || wd_security_control_state(c) != WD_SECURITY_CONTROL_HANDSHAKE)
        return -EINVAL;
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (r->pending[i].kind == WD_SECURITY_OWNER_CONTROL && r->pending[i].object.control == c)
            return -EALREADY;
    return allocate(r, free_pending(r),
                    (struct entry){.kind = WD_SECURITY_OWNER_CONTROL, .channel = WD_SECURITY_CHANNEL_CONTROL, .object.control = c}, h);
}
int wd_security_session_track_auxiliary(struct wd_security_session_registry* r, wd_security_handle parent, struct wd_security_auxiliary* a,
                                        wd_security_handle* h) {
    if (!h)
        return -EINVAL;
    *h = 0;
    if (!r || !parent || parent != wd_security_session_current(r) || !a || wd_security_auxiliary_state(a) != WD_SECURITY_AUX_HANDSHAKE ||
        !wd_security_auxiliary_belongs(a, wd_security_control_keys(r->control.object.control)))
        return -EACCES;
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (r->pending[i].kind == WD_SECURITY_OWNER_AUXILIARY && r->pending[i].object.auxiliary == a)
            return -EALREADY;
    return allocate(r, free_pending(r), (struct entry){.kind = WD_SECURITY_OWNER_AUXILIARY, .object.auxiliary = a}, h);
}
int wd_security_session_track_path(struct wd_security_session_registry* r, wd_security_handle parent, struct wd_security_path* p,
                                   wd_security_handle* h) {
    if (!h)
        return -EINVAL;
    *h = 0;
    if (!r || !parent || parent != wd_security_session_current(r) || !p || !wd_security_path_belongs(p, r->control.object.control))
        return -EACCES;
    enum wd_security_udp_domain d = wd_security_path_domain(p);
    if (!domain_valid(d))
        return -EINVAL;
    struct entry* slot = &r->paths[d - 1u];
    if (slot->handle)
        return -EALREADY;
    return allocate(r, slot, (struct entry){.kind = WD_SECURITY_OWNER_PATH, .object.path = p}, h);
}
wd_security_handle wd_security_session_current(const struct wd_security_session_registry* r) {
    return r && r->control.handle && wd_security_keys_live(wd_security_control_keys(r->control.object.control)) ? r->control.handle : 0;
}
int wd_security_session_commit(struct wd_security_session_registry* r, wd_security_handle h, uint64_t now) {
    struct entry* e = pending(r, h);
    if (!e)
        return -ENOENT;
    if (e->kind == WD_SECURITY_OWNER_CONTROL)
    {
        if (wd_security_control_state(e->object.control) != WD_SECURITY_CONTROL_AUTH_READY)
            return -EACCES;
        if (h <= r->committed)
        {
            ++r->metrics.stale_rejections;
            drop(r, e, 0);
            return -ESTALE;
        }
        unsigned char sid[WD_SECURITY_SID_BYTES], old[WD_SECURITY_SID_BYTES];
        int           rc = wd_security_control_sid(e->object.control, sid);
        if (rc)
            return rc;
        if (r->control.handle && !wd_security_control_sid(r->control.object.control, old) && !CRYPTO_memcmp(sid, old, sizeof(sid)))
        {
            drop(r, e, 0);
            return -EEXIST;
        }
        rc = wd_security_control_admit(e->object.control, now);
        if (rc)
        {
            drop(r, e, 0);
            return rc;
        }
        ++r->metrics.control_admissions;
        if (r->control.handle)
            ++r->metrics.control_replacements;
        retire_current(r);
        r->control = *e;
        memset(e, 0, sizeof(*e));
        r->committed = h;
        return 0;
    }
    if (e->kind != WD_SECURITY_OWNER_AUXILIARY || !wd_security_session_current(r) ||
        wd_security_auxiliary_state(e->object.auxiliary) != WD_SECURITY_AUX_CANDIDATE)
        return -EACCES;
    enum wd_security_channel_class ch = wd_security_auxiliary_channel(e->object.auxiliary);
    if (!auxiliary_class(ch))
        return -EPROTO;
    int rc = wd_security_auxiliary_admit(e->object.auxiliary, now);
    if (rc)
    {
        drop(r, e, 0);
        return rc;
    }
    struct entry* slot = &r->auxiliary[ch - WD_SECURITY_CHANNEL_INPUT];
    ++r->metrics.auxiliary_admissions;
    drop(r, slot, 1);
    e->channel = ch;
    *slot      = *e;
    memset(e, 0, sizeof(*e));
    return 0;
}
static int entry_live(const struct wd_security_session_registry* r, const struct entry* e) {
    if (!e)
        return 0;
    switch (e->kind)
    {
    case WD_SECURITY_OWNER_CONTROL:
        return (e != &r->control || wd_security_session_current(r)) &&
               wd_security_control_state(e->object.control) != WD_SECURITY_CONTROL_CLOSED;
    case WD_SECURITY_OWNER_AUXILIARY: {
        enum wd_security_auxiliary_state state = wd_security_auxiliary_state(e->object.auxiliary);
        return wd_security_session_current(r) && state != WD_SECURITY_AUX_CLOSED &&
               (state != WD_SECURITY_AUX_READY || wd_security_auxiliary_bound(e->object.auxiliary));
    }
    case WD_SECURITY_OWNER_PATH:
        return wd_security_session_current(r) && wd_security_path_belongs(e->object.path, r->control.object.control);
    }
    return 0;
}
struct wd_security_control* wd_security_session_control(const struct wd_security_session_registry* r, wd_security_handle h) {
    const struct entry* e = find(r, h);
    return e && e->kind == WD_SECURITY_OWNER_CONTROL && entry_live(r, e) ? e->object.control : NULL;
}
struct wd_security_auxiliary* wd_security_session_auxiliary(const struct wd_security_session_registry* r, wd_security_handle h) {
    const struct entry* e = find(r, h);
    return e && e->kind == WD_SECURITY_OWNER_AUXILIARY && entry_live(r, e) ? e->object.auxiliary : NULL;
}
struct wd_security_path* wd_security_session_path(const struct wd_security_session_registry* r, wd_security_handle h) {
    const struct entry* e = find(r, h);
    return e && e->kind == WD_SECURITY_OWNER_PATH && entry_live(r, e) ? e->object.path : NULL;
}
wd_security_handle wd_security_session_current_auxiliary(const struct wd_security_session_registry* r,
                                                         enum wd_security_channel_class             channel) {
    if (!r || !auxiliary_class(channel))
        return 0;
    const struct entry* e = &r->auxiliary[channel - WD_SECURITY_CHANNEL_INPUT];
    return e->handle && entry_live(r, e) ? e->handle : 0;
}
int wd_security_session_live(const struct wd_security_session_registry* r, wd_security_handle h) {
    return entry_live(r, find(r, h));
}
int wd_security_session_dispatchable(const struct wd_security_session_registry* r, wd_security_handle h) {
    if (!h || !wd_security_session_current(r))
        return 0;
    if (r->control.handle == h)
        return 1; /* negotiation messages included */
    for (size_t i = 0; i < sizeof(r->auxiliary) / sizeof(r->auxiliary[0]); ++i)
        if (r->auxiliary[i].handle == h)
            return wd_security_auxiliary_current(r->auxiliary[i].object.auxiliary);
    for (size_t i = 0; i < 2; ++i)
        if (r->paths[i].handle == h)
            return wd_security_path_ready(r->paths[i].object.path);
    return 0;
}
int wd_security_session_mark_active(struct wd_security_session_registry* r, wd_security_handle h, uint64_t now) {
    if (!h || h != wd_security_session_current(r))
        return -EACCES;
    const struct wd_server_config_payload* cfg = wd_security_control_negotiated_config(r->control.object.control);
    if (!cfg || (cfg->tile_transport != WD_TILE_TCP && !r->paths[0].handle) || !r->auxiliary[0].handle || !r->auxiliary[1].handle ||
        !wd_security_auxiliary_bound(r->auxiliary[0].object.auxiliary) || !wd_security_auxiliary_bound(r->auxiliary[1].object.auxiliary))
        return -EACCES;
    int rc = wd_security_control_mark_active(r->control.object.control, now);
    wd_security_session_reap(r);
    return rc;
}
int wd_security_session_retire(struct wd_security_session_registry* r, wd_security_handle h) {
    if (!r || !h)
        return -EINVAL;
    struct entry* e = pending(r, h);
    if (e)
    {
        drop(r, e, 0);
        return 0;
    }
    if (r->control.handle == h || r->auxiliary[0].handle == h || r->paths[0].handle == h)
    {
        retire_current(r);
        return 0;
    }
    for (size_t i = 1; i < sizeof(r->auxiliary) / sizeof(r->auxiliary[0]); ++i)
        if (r->auxiliary[i].handle == h)
        {
            drop(r, &r->auxiliary[i], 1);
            return 0;
        }
    if (r->paths[1].handle == h)
    {
        drop(r, &r->paths[1], 1);
        return 0;
    }
    return -ENOENT;
}
void wd_security_session_reap(struct wd_security_session_registry* r) {
    if (!r)
        return;
    if (r->control.handle && !wd_security_session_current(r))
        retire_current(r);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
    {
        struct entry* e = &r->pending[i];
        if (e->handle && !wd_security_session_live(r, e->handle))
            drop(r, e, 0);
    }
    for (size_t i = 0; i < sizeof(r->auxiliary) / sizeof(r->auxiliary[0]); ++i)
    {
        wd_security_handle h = r->auxiliary[i].handle;
        if (h && !wd_security_session_auxiliary(r, h))
            (void)wd_security_session_retire(r, h);
    }
    for (size_t i = 0; i < 2; ++i)
    {
        wd_security_handle h = r->paths[i].handle;
        if (h && !wd_security_session_path(r, h))
            (void)wd_security_session_retire(r, h);
    }
}
int wd_security_session_step(struct wd_security_session_registry* r, wd_security_handle h, uint64_t now, struct wd_tcp_message* m) {
    if (!m)
        return -EINVAL;
    memset(m, 0, sizeof(*m));
    struct wd_security_control*   c  = wd_security_session_control(r, h);
    struct wd_security_auxiliary* a  = wd_security_session_auxiliary(r, h);
    int                           rc = c ? wd_security_control_step(c, now, m) : a ? wd_security_auxiliary_step(a, now, m) : -ESTALE;
    wd_security_session_reap(r);
    if (rc == 1 && !wd_security_session_dispatchable(r, h))
    {
        wd_tcp_message_release(m);
        return -ESTALE;
    }
    return rc;
}

struct io_slot {
    uint64_t           cookie, registry;
    wd_security_handle owner;
    struct wd_buffer*  buffer;
};
struct wd_security_io {
    size_t         capacity, pending;
    uint64_t       serial;
    struct io_slot slots[];
};
int wd_security_io_create(struct wd_security_io** out, size_t slots) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!slots || slots > (SIZE_MAX - sizeof(struct wd_security_io)) / sizeof(struct io_slot))
        return -EINVAL;
    struct wd_security_io* io = calloc(1, sizeof(*io) + slots * sizeof(struct io_slot));
    if (!io)
        return -ENOMEM;
    io->capacity = slots;
    *out         = io;
    return 0;
}
int wd_security_io_destroy(struct wd_security_io* io) {
    if (!io)
        return 0;
    if (io->pending)
        return -EBUSY;
    free(io);
    return 0;
}
int wd_security_io_begin(struct wd_security_io* io, const struct wd_security_session_registry* r, size_t slot, wd_security_handle owner,
                         struct wd_buffer* buffer, uint64_t* cookie) {
    if (!cookie)
        return -EINVAL;
    *cookie = 0;
    if (!io || slot >= io->capacity || !buffer)
        return -EINVAL;
    if (!wd_security_session_live(r, owner))
        return -ESTALE;
    if (io->slots[slot].cookie)
        return -EBUSY;
    if (io->serial >= (UINT64_MAX - (io->capacity - 1u)) / io->capacity)
        return -EOVERFLOW;
    uint64_t id     = ++io->serial * io->capacity + slot;
    io->slots[slot] = (struct io_slot){.cookie = id, .registry = r->identity, .owner = owner, .buffer = wd_buffer_retain(buffer)};
    ++io->pending;
    *cookie = id;
    return 0;
}
int wd_security_io_complete(struct wd_security_io* io, const struct wd_security_session_registry* r, uint64_t cookie,
                            wd_security_handle* owner, struct wd_buffer** buffer) {
    if (!owner || !buffer)
        return -EINVAL;
    *owner  = 0;
    *buffer = NULL;
    if (!io || !cookie)
        return -EINVAL;
    struct io_slot* slot = &io->slots[cookie % io->capacity];
    if (slot->cookie != cookie)
        return -ESTALE;
    struct io_slot done = *slot;
    memset(slot, 0, sizeof(*slot));
    --io->pending;
    if (!r || done.registry != r->identity || !wd_security_session_live(r, done.owner))
    {
        wd_buffer_release(done.buffer);
        return 0;
    }
    *owner  = done.owner;
    *buffer = done.buffer;
    return 1;
}

void wd_security_session_get_metrics(const struct wd_security_session_registry* r, struct wd_security_session_metrics* out) {
    if (!out)
        return;
    *out = (struct wd_security_session_metrics){0};
    if (!r)
        return;
    *out = r->metrics;
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        if (r->pending[i].handle)
            ++out->pending;
    out->active_control =
        (unsigned int)(r->control.handle && wd_security_control_state(r->control.object.control) == WD_SECURITY_CONTROL_ACTIVE);
}
