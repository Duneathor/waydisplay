#define _GNU_SOURCE
#include "wd_security_auth_pool.h"

#include "wd_security_memory.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define SLOT_COUNT (WD_SECURITY_AUTH_WORKERS + WD_SECURITY_AUTH_PENDING_ENTRIES)
enum job_state { JOB_FREE, JOB_QUEUED, JOB_RUNNING, JOB_DONE, JOB_ABANDONED };
struct job {
    enum job_state                   state;
    uint64_t                         ticket;
    size_t                           length;
    unsigned char                    password[WD_SECURITY_PASSWORD_MAX_BYTES];
    enum wd_security_password_result result;
};
struct bucket {
    uint64_t     last_ms;
    unsigned int tokens;
};
struct source_entry {
    int           used;
    uint32_t      address;
    struct bucket bucket;
};
struct wd_security_auth_pool {
    const struct wd_security_backend* backend;
    struct wd_security_credential     credential;
    pthread_mutex_t                   lock;
    pthread_cond_t                    ready;
    pthread_t                         workers[WD_SECURITY_AUTH_WORKERS];
    size_t                            started;
    int                               notify_fd, stopping;
    uint64_t                          last_ticket;
    struct wd_security_auth_metrics   metrics;
    struct bucket                     global;
    struct source_entry               sources[WD_SECURITY_AUTH_RATE_TABLE_ENTRIES];
    struct job                        jobs[SLOT_COUNT];
};

/* Preserve fractional refill time unless fully replenished. A backwards
 * timestamp cannot grant credit. Full buckets may safely be forgotten. */
static void refill(struct bucket* b, uint64_t now, unsigned int burst, uint64_t period) {
    if (now < b->last_ms)
        return;
    if (b->tokens == burst)
    {
        b->last_ms = now;
        return;
    }
    uint64_t earned = (now - b->last_ms) / period;
    if (earned >= burst - b->tokens)
    {
        b->tokens  = burst;
        b->last_ms = now;
    }
    else
    {
        b->tokens += (unsigned int)earned;
        b->last_ms += earned * period;
    }
}

static int admit(struct wd_security_auth_pool* p, uint32_t source, uint64_t now) {
    refill(&p->global, now, WD_SECURITY_AUTH_GLOBAL_BURST, WD_SECURITY_AUTH_GLOBAL_REFILL_MS);
    if (!p->global.tokens)
        return 0;
    struct source_entry *match = NULL, *available = NULL;
    for (size_t i = 0; i < WD_SECURITY_AUTH_RATE_TABLE_ENTRIES; ++i)
    {
        struct source_entry* entry = &p->sources[i];
        if (entry->used && entry->address == source)
        {
            match = entry;
            break;
        }
        if (!entry->used)
        {
            available = entry;
            continue;
        }
        refill(&entry->bucket, now, WD_SECURITY_AUTH_SOURCE_BURST, WD_SECURITY_AUTH_SOURCE_REFILL_MS);
        if (!available && entry->bucket.tokens == WD_SECURITY_AUTH_SOURCE_BURST)
            available = entry;
    }
    if (!match)
    {
        if (!available)
            return 0; /* never evict a throttled source */
        match  = available;
        *match = (struct source_entry){.used = 1, .address = source, .bucket = {.last_ms = now, .tokens = WD_SECURITY_AUTH_SOURCE_BURST}};
    }
    refill(&match->bucket, now, WD_SECURITY_AUTH_SOURCE_BURST, WD_SECURITY_AUTH_SOURCE_REFILL_MS);
    if (!match->bucket.tokens)
        return 0;
    --match->bucket.tokens;
    --p->global.tokens;
    return 1;
}

static void clear_job(struct job* job) {
    OPENSSL_cleanse(job, sizeof(*job));
}
static void notify(struct wd_security_auth_pool* p) {
    uint64_t one = 1;
    ssize_t  n;
    do
    {
        n = write(p->notify_fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    /* Saturation implies the eventfd is already readable. */
}
static void* worker(void* arg) {
    struct wd_security_auth_pool* p = arg;
    pthread_mutex_lock(&p->lock);
    for (;;)
    {
        if (p->stopping)
            break;
        struct job* job = NULL;
        for (size_t i = 0; i < SLOT_COUNT; ++i)
            if (p->jobs[i].state == JOB_QUEUED && (!job || p->jobs[i].ticket < job->ticket))
                job = &p->jobs[i];
        if (!job)
        {
            pthread_cond_wait(&p->ready, &p->lock);
            continue;
        }
        job->state = JOB_RUNNING;
        pthread_mutex_unlock(&p->lock);
        enum wd_security_password_result result = wd_security_credential_verify(p->backend, &p->credential, job->password, job->length);
        OPENSSL_cleanse(job->password, sizeof(job->password));
        pthread_mutex_lock(&p->lock);
        if (result == WD_SECURITY_PASSWORD_MATCH)
            ++p->metrics.matches;
        else if (result == WD_SECURITY_PASSWORD_ERROR)
            ++p->metrics.errors;
        else
            ++p->metrics.mismatches;
        if (p->stopping || job->state == JOB_ABANDONED)
            clear_job(job);
        else
        {
            job->length = 0;
            job->result = result;
            job->state  = JOB_DONE;
        }
        notify(p);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

int wd_security_auth_pool_create(struct wd_security_auth_pool** out, const struct wd_security_backend* backend,
                                 const struct wd_security_credential* credential) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!backend || !credential || !credential->lanes || credential->lanes > WD_SECURITY_ARGON2_MAX_LANES || !credential->iterations ||
        credential->iterations > WD_SECURITY_ARGON2_MAX_ITERATIONS || credential->memory_kib < 8u * credential->lanes ||
        credential->memory_kib > WD_SECURITY_ARGON2_MAX_MEMORY_KIB)
        return -EINVAL;
    struct wd_security_auth_pool* p = wd_security_secret_alloc(sizeof(*p));
    if (!p)
        return -ENOMEM;
    p->backend       = backend;
    p->credential    = *credential;
    p->global.tokens = WD_SECURITY_AUTH_GLOBAL_BURST;
    int rc           = pthread_mutex_init(&p->lock, NULL);
    if (rc)
        goto free_pool;
    rc = pthread_cond_init(&p->ready, NULL);
    if (rc)
        goto free_lock;
    p->notify_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (p->notify_fd < 0)
    {
        rc = errno;
        goto free_cond;
    }
    for (; p->started < WD_SECURITY_AUTH_WORKERS; ++p->started)
    {
        rc = pthread_create(&p->workers[p->started], NULL, worker, p);
        if (rc)
        {
            wd_security_auth_pool_destroy(p);
            return -rc;
        }
    }
    *out = p;
    return 0;
free_cond:
    pthread_cond_destroy(&p->ready);
free_lock:
    pthread_mutex_destroy(&p->lock);
free_pool:
    wd_security_secret_free(p, sizeof(*p));
    return -rc;
}

void wd_security_auth_pool_destroy(struct wd_security_auth_pool* p) {
    if (!p)
        return;
    pthread_mutex_lock(&p->lock);
    p->stopping = 1;
    for (size_t i = 0; i < SLOT_COUNT; ++i)
        if (p->jobs[i].state != JOB_RUNNING && p->jobs[i].state != JOB_ABANDONED)
            clear_job(&p->jobs[i]);
    pthread_cond_broadcast(&p->ready);
    pthread_mutex_unlock(&p->lock);
    for (size_t i = 0; i < p->started; ++i)
        pthread_join(p->workers[i], NULL);
    close(p->notify_fd);
    pthread_cond_destroy(&p->ready);
    pthread_mutex_destroy(&p->lock);
    wd_security_secret_free(p, sizeof(*p));
}
int wd_security_auth_pool_fd(const struct wd_security_auth_pool* p) {
    return p ? p->notify_fd : -1;
}
void wd_security_auth_pool_drain(struct wd_security_auth_pool* p) {
    if (!p)
        return;
    uint64_t value;
    ssize_t  n;
    do
    {
        n = read(p->notify_fd, &value, sizeof(value));
    } while (n < 0 && errno == EINTR);
}
int wd_security_auth_pool_submit(struct wd_security_auth_pool* p, uint32_t source, uint64_t now, const unsigned char* password,
                                 size_t length, uint64_t* ticket) {
    if (!ticket)
        return -EINVAL;
    *ticket = 0;
    if (!p || !wd_security_password_valid(password, length))
        return -EINVAL;
    pthread_mutex_lock(&p->lock);
    struct job* slot = NULL;
    for (size_t i = 0; i < SLOT_COUNT; ++i)
    {
        if (p->jobs[i].state == JOB_FREE && !slot)
            slot = &p->jobs[i];
    }
    int rc = -EAGAIN;
    /* Include jobs reserved for idle workers when determining queue capacity. */
    if (p->stopping || p->last_ticket == UINT64_MAX)
        rc = -EOVERFLOW;
    else if (!slot)
        ++p->metrics.queue_full;
    else if (!admit(p, source, now))
        ++p->metrics.rate_limited;
    else
    {
        ++p->metrics.submitted;
        slot->state  = JOB_QUEUED;
        slot->ticket = ++p->last_ticket;
        slot->length = length;
        memcpy(slot->password, password, length);
        *ticket = slot->ticket;
        pthread_cond_signal(&p->ready);
        rc = 0;
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}
static struct job* find_job(struct wd_security_auth_pool* p, uint64_t ticket) {
    if (!ticket)
        return NULL;
    for (size_t i = 0; i < SLOT_COUNT; ++i)
        if (p->jobs[i].state != JOB_FREE && p->jobs[i].ticket == ticket)
            return &p->jobs[i];
    return NULL;
}
int wd_security_auth_pool_take(struct wd_security_auth_pool* p, uint64_t ticket, enum wd_security_password_result* result) {
    if (!p || !result)
        return -EINVAL;
    pthread_mutex_lock(&p->lock);
    struct job* job = find_job(p, ticket);
    int         rc  = -ENOENT;
    if (job && job->state != JOB_ABANDONED)
    {
        rc = 0;
        if (job->state == JOB_DONE)
        {
            *result = job->result;
            clear_job(job);
            rc = 1;
        }
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}
void wd_security_auth_pool_cancel(struct wd_security_auth_pool* p, uint64_t ticket) {
    if (!p || !ticket)
        return;
    pthread_mutex_lock(&p->lock);
    struct job* job = find_job(p, ticket);
    if (job && job->state != JOB_ABANDONED)
    {
        ++p->metrics.cancelled;
        if (job->state == JOB_RUNNING)
            job->state = JOB_ABANDONED;
        else
            clear_job(job);
    }
    pthread_mutex_unlock(&p->lock);
}

void wd_security_auth_pool_get_metrics(struct wd_security_auth_pool* p, struct wd_security_auth_metrics* out) {
    if (!out)
        return;
    *out = (struct wd_security_auth_metrics){0};
    if (!p)
        return;
    pthread_mutex_lock(&p->lock);
    *out = p->metrics;
    for (size_t i = 0; i < SLOT_COUNT; ++i)
    {
        enum job_state state = p->jobs[i].state;
        if (state != JOB_FREE)
            ++out->occupied;
        if (state == JOB_RUNNING || state == JOB_ABANDONED)
            ++out->running;
    }
    pthread_mutex_unlock(&p->lock);
}
