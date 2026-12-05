#define _GNU_SOURCE
#include "test_temp.h"
#include "waydisplay/wd_security.h"
#include "wd_security_auth.h"
#include "wd_security_memory.h"
#include "wd_security_storage.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Independent libargon2 vector also used in test_credentials.c. Low cost
 * keeps protocol tests fast; actual provisioning uses wd_config defaults. */
static const unsigned char verifier[] = "$argon2id$v=19$m=32,t=3,p=4$MDEyMzQ1Njc4OWFiY2RlZg$bZslpK/t+pHLC4TfFirzMeIMiyNjHAO/7JJGrU2I8uE";
static const unsigned char password[] = "password";
static void                take(struct wd_security_auth_pool* p, uint64_t ticket, enum wd_security_password_result expected) {
    struct pollfd fd = {.fd = wd_security_auth_pool_fd(p), .events = POLLIN};
    for (unsigned int i = 0; i < 100; ++i)
    {
        enum wd_security_password_result result = WD_SECURITY_PASSWORD_ERROR;
        int                              rc     = wd_security_auth_pool_take(p, ticket, &result);
        if (rc == 1)
        {
            WD_TEST_CHECK(result == expected);
            return;
        }
        WD_TEST_CHECK(rc == 0);
        WD_TEST_CHECK(poll(&fd, 1, 100) >= 0);
        wd_security_auth_pool_drain(p);
    }
    WD_TEST_CHECK(0);
}
static struct wd_security_auth_pool* make_pool(struct wd_security_backend* backend, const struct wd_security_credential* credential) {
    struct wd_security_auth_pool* p = NULL;
    WD_TEST_CHECK(wd_security_auth_pool_create(&p, backend, credential) == 0 && p);
    return p;
}
static int submit(struct wd_security_auth_pool* p, uint32_t source, uint64_t now, uint64_t* ticket) {
    return wd_security_auth_pool_submit(p, source, now, password, sizeof(password) - 1u, ticket);
}
static void pool_tests(struct wd_security_backend* backend, const struct wd_security_credential* credential) {
    struct wd_security_auth_pool* p      = make_pool(backend, credential);
    uint64_t                      ticket = 0, old = 0;
    /* A failed or cancelled job cannot refund a token. */
    for (unsigned int i = 0; i < WD_SECURITY_AUTH_SOURCE_BURST; ++i)
    {
        WD_TEST_CHECK(submit(p, 1, 100, &ticket) == 0 && ticket > old);
        old = ticket;
        take(p, ticket, WD_SECURITY_PASSWORD_MATCH);
    }
    WD_TEST_CHECK(submit(p, 1, 100, &ticket) == -EAGAIN && !ticket);
    WD_TEST_CHECK(submit(p, 1, 100 + WD_SECURITY_AUTH_SOURCE_REFILL_MS - 1u, &ticket) == -EAGAIN);
    WD_TEST_CHECK(submit(p, 1, 100 + WD_SECURITY_AUTH_SOURCE_REFILL_MS, &ticket) == 0);
    wd_security_auth_pool_cancel(p, ticket);
    enum wd_security_password_result result;
    WD_TEST_CHECK(wd_security_auth_pool_take(p, ticket, &result) == -ENOENT);
    WD_TEST_CHECK(submit(p, 1, 100 + WD_SECURITY_AUTH_SOURCE_REFILL_MS, &ticket) == -EAGAIN);
    struct wd_security_auth_metrics metrics;
    wd_security_auth_pool_get_metrics(p, &metrics);
    WD_TEST_CHECK(metrics.submitted == WD_SECURITY_AUTH_SOURCE_BURST + 1u && metrics.cancelled == 1 && metrics.rate_limited == 3);
    WD_TEST_CHECK(metrics.matches >= WD_SECURITY_AUTH_SOURCE_BURST && metrics.running <= metrics.occupied);
    wd_security_auth_pool_destroy(p);

    p = make_pool(backend, credential);
    for (unsigned int i = 0; i < WD_SECURITY_AUTH_GLOBAL_BURST; ++i)
    {
        WD_TEST_CHECK(submit(p, 100 + i, 100, &ticket) == 0);
        take(p, ticket, WD_SECURITY_PASSWORD_MATCH);
    }
    WD_TEST_CHECK(submit(p, 999, 100, &ticket) == -EAGAIN);
    WD_TEST_CHECK(submit(p, 999, 100 + WD_SECURITY_AUTH_GLOBAL_REFILL_MS, &ticket) == 0);
    take(p, ticket, WD_SECURITY_PASSWORD_MATCH);
    wd_security_auth_pool_destroy(p);

    p = make_pool(backend, credential);
    uint64_t tickets[WD_SECURITY_AUTH_WORKERS + WD_SECURITY_AUTH_PENDING_ENTRIES];
    for (size_t i = 0; i < sizeof(tickets) / sizeof(tickets[0]); ++i)
        WD_TEST_CHECK(submit(p, (uint32_t)i + 1u, 100, &tickets[i]) == 0);
    /* Even finished jobs occupy slots until the owner consumes them. */
    WD_TEST_CHECK(submit(p, 999, 100, &ticket) == -EAGAIN);
    wd_security_auth_pool_get_metrics(p, &metrics);
    WD_TEST_CHECK(metrics.queue_full == 1 && metrics.occupied == sizeof(tickets) / sizeof(tickets[0]));
    take(p, tickets[0], WD_SECURITY_PASSWORD_MATCH);
    WD_TEST_CHECK(submit(p, 999, 100, &ticket) == 0 && ticket > tickets[0]);
    WD_TEST_CHECK(wd_security_auth_pool_take(p, tickets[0], &result) == -ENOENT);
    for (size_t i = 1; i < sizeof(tickets) / sizeof(tickets[0]); ++i)
        wd_security_auth_pool_cancel(p, tickets[i]);
    take(p, ticket, WD_SECURITY_PASSWORD_MATCH);
    wd_security_auth_pool_destroy(p);
}

static void pump(struct wd_security_tls* from, struct wd_security_tls* to) {
    unsigned char bytes[37];
    size_t        n = wd_security_tls_output_pending(from), space = wd_security_tls_input_space(to);
    if (n > space)
        n = space;
    if (n > sizeof(bytes))
        n = sizeof(bytes);
    if (n)
    {
        WD_TEST_CHECK(wd_security_tls_drain(from, bytes, n) == (ssize_t)n);
        WD_TEST_CHECK(wd_security_tls_feed(to, bytes, n) == (ssize_t)n);
    }
}
static void connect_pair(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, enum wd_security_channel_class channel,
                         struct wd_security_tls** c, struct wd_security_tls** s) {
    WD_TEST_CHECK(wd_security_tls_connect(c, channel, pin, 100) == 0);
    WD_TEST_CHECK(wd_security_tls_accept(s, profile, 100) == 0);
    int cr = -EAGAIN, sr = -EAGAIN;
    for (unsigned int i = 0; i < 10000; ++i)
    {
        if (cr == -EAGAIN)
            cr = wd_security_tls_handshake(*c, 100);
        pump(*c, *s);
        if (sr == -EAGAIN)
            sr = wd_security_tls_handshake(*s, 100);
        pump(*s, *c);
        WD_TEST_CHECK((cr == 1 || cr == -EAGAIN) && (sr == 1 || sr == -EAGAIN));
        if (cr == 1 && sr == 1)
            return;
    }
    WD_TEST_CHECK(0);
}
static int step(struct wd_security_auth* a, uint64_t now) {
    int rc;
    do
    {
        rc = wd_security_auth_step(a, now);
    } while (!rc);
    return rc;
}
static void reject_unauthed(struct wd_security_auth* a) {
    unsigned char sid[WD_SECURITY_SID_BYTES], zero[WD_SECURITY_SID_BYTES] = {0};
    memset(sid, 0xA5, sizeof(sid));
    WD_TEST_CHECK(wd_security_auth_sid(a, sid) == -EACCES && !memcmp(sid, zero, sizeof(sid)));
    unsigned char root[WD_SECURITY_SHA384_BYTES], zero_root[WD_SECURITY_SHA384_BYTES] = {0};
    memset(root, 0xA5, sizeof(root));
    int server = -1;
    WD_TEST_CHECK(wd_security_auth_export_root(a, root, &server) == -EACCES && !server && !memcmp(root, zero_root, sizeof(root)));
    WD_TEST_CHECK(wd_security_auth_begin_negotiation(a, 100) == -EACCES);
    WD_TEST_CHECK(wd_security_auth_mark_active(a, 100) == -EACCES);
}
static void auth_pair(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct wd_security_auth_pool* pool,
                      const unsigned char* pw, size_t length, uint32_t peer, int success, unsigned char sid[WD_SECURITY_SID_BYTES]) {
    struct wd_security_tls *c, *s;
    connect_pair(profile, pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    struct wd_security_auth *ca = NULL, *sa = NULL, *extra = NULL;
    WD_TEST_CHECK(wd_security_auth_client_create(&extra, s, pw, length, 100) < 0 && !extra);
    WD_TEST_CHECK(wd_security_auth_client_create(&ca, c, pw, length, 100) == 0);
    WD_TEST_CHECK(wd_security_auth_server_create(&sa, s, pool, peer, 100) == 0);
    WD_TEST_CHECK(wd_security_auth_server_create(&extra, s, pool, peer, 100) < 0 && !extra);
    reject_unauthed(ca);
    reject_unauthed(sa);
    int cr = -EAGAIN, sr = -EAGAIN;
    for (unsigned int i = 0; i < 10000; ++i)
    {
        if (cr == -EAGAIN)
            cr = step(ca, 100);
        pump(c, s);
        if (sr == -EAGAIN)
            sr = step(sa, 100);
        pump(s, c);
        if (cr != -EAGAIN && sr != -EAGAIN)
            break;
        if (wd_security_auth_state(sa) == WD_SECURITY_AUTH_VERIFYING)
        {
            struct pollfd fd = {.fd = wd_security_auth_pool_fd(pool), .events = POLLIN};
            WD_TEST_CHECK(poll(&fd, 1, 100) >= 0);
            wd_security_auth_pool_drain(pool);
        }
    }
    WD_TEST_CHECK(cr == (success ? 1 : -EACCES) && sr == cr);
    if (success)
    {
        unsigned char other[WD_SECURITY_SID_BYTES];
        WD_TEST_CHECK(wd_security_auth_sid(ca, sid) == 0 && wd_security_auth_sid(sa, other) == 0);
        WD_TEST_CHECK(!memcmp(sid, other, sizeof(other)));
        WD_TEST_CHECK(wd_security_auth_mark_active(sa, 100) == -EACCES);
        WD_TEST_CHECK(wd_security_auth_begin_negotiation(sa, 101) == 0);
        WD_TEST_CHECK(wd_security_auth_begin_negotiation(sa, 101) == -EACCES);
        WD_TEST_CHECK(wd_security_auth_mark_active(sa, 102) == 0 && wd_security_auth_deadline(sa) == 0);
        /* Auth reader must not consume following application bytes. */
        const char data[] = "application";
        char       got[sizeof(data)];
        WD_TEST_CHECK(wd_security_tls_write(c, data, sizeof(data)) == (ssize_t)sizeof(data));
        while (wd_security_tls_output_pending(c))
            pump(c, s);
        WD_TEST_CHECK(wd_security_tls_read(s, got, sizeof(got)) == (ssize_t)sizeof(got) && !memcmp(got, data, sizeof(data)));
        wd_security_auth_close(sa);
        reject_unauthed(sa);
    }
    else
    {
        WD_TEST_CHECK(wd_security_auth_failure_queued(sa) && !wd_security_auth_failure_queued(ca));
        reject_unauthed(ca);
        reject_unauthed(sa);
    }
    wd_security_auth_destroy(ca);
    wd_security_auth_destroy(sa);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
}

/* A full queue yields the same encrypted failure frame as a wrong
 * password, even if the supplied password would otherwise succeed. */
static void saturated_auth(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct wd_security_backend* backend,
                           const struct wd_security_credential* credential) {
    struct wd_security_auth_pool* pool = make_pool(backend, credential);
    uint64_t                      tickets[WD_SECURITY_AUTH_WORKERS + WD_SECURITY_AUTH_PENDING_ENTRIES];
    unsigned char                 sid[WD_SECURITY_SID_BYTES];
    for (size_t i = 0; i < sizeof(tickets) / sizeof(tickets[0]); ++i)
        WD_TEST_CHECK(!submit(pool, (uint32_t)i + 1u, 100, &tickets[i]));
    auth_pair(profile, pin, pool, password, sizeof(password) - 1u, 999, 0, sid);
    struct wd_security_auth_metrics metrics;
    wd_security_auth_pool_get_metrics(pool, &metrics);
    WD_TEST_CHECK(metrics.queue_full == 1 && metrics.submitted == sizeof(tickets) / sizeof(tickets[0]));
    for (size_t i = 0; i < sizeof(tickets) / sizeof(tickets[0]); ++i)
        take(pool, tickets[i], WD_SECURITY_PASSWORD_MATCH);
    auth_pair(profile, pin, pool, password, sizeof(password) - 1u, 999, 1, sid);
    wd_security_auth_pool_destroy(pool);
}

static void malformed(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct wd_security_auth_pool* pool,
                      const unsigned char* data, size_t length, int expected) {
    struct wd_security_tls *c, *s;
    connect_pair(profile, pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    struct wd_security_auth* a = NULL;
    WD_TEST_CHECK(wd_security_auth_server_create(&a, s, pool, 9, 100) == 0);
    WD_TEST_CHECK(wd_security_tls_write(c, data, length) == (ssize_t)length);
    while (wd_security_tls_output_pending(c))
        pump(c, s);
    int rc = step(a, 100);
    if (expected == -ETIMEDOUT)
    {
        WD_TEST_CHECK(rc == -EAGAIN);
        rc = step(a, wd_security_auth_deadline(a));
    }
    WD_TEST_CHECK(rc == expected && !wd_security_auth_failure_queued(a));
    reject_unauthed(a);
    WD_TEST_CHECK(step(a, 100) == expected);
    wd_security_auth_destroy(a);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
}
/* Exercise the raw auth parser over verified TLS. A complete malformed
 * frame or a truncated request must never reserve an Argon2 worker. */
static void malformed_matrix(struct wd_security_tls_server* profile, const struct wd_security_pin* pin,
                             struct wd_security_auth_pool* pool) {
    const unsigned char             valid[] = {'W', 'D', 'S', 'C', 1, 0, 1, 0, 3, 0, 0, 0, 1, 0, 'x'};
    struct wd_security_auth_metrics before, after;
    wd_security_auth_pool_get_metrics(pool, &before);
    for (size_t n = 1; n < sizeof(valid); ++n)
        malformed(profile, pin, pool, valid, n, -ETIMEDOUT);
    for (size_t i = 0; i < WD_SECURITY_TCP_HEADER_WIRE_SIZE; ++i)
    {
        unsigned char raw[sizeof(valid)];
        memcpy(raw, valid, sizeof(raw));
        /* Larger plausible payload lengths would wait for bytes, so use a
         * high bit on the length bytes, or zero on the low byte. */
        raw[i] ^= i == 8 ? 3u : 0x80u;
        malformed(profile, pin, pool, raw, sizeof(raw), -EPROTO);
    }
    wd_security_auth_pool_get_metrics(pool, &after);
    WD_TEST_CHECK(after.submitted == before.submitted && after.rate_limited == before.rate_limited &&
                  after.queue_full == before.queue_full && !after.occupied);
}

/* A peer that completed TLS but never supplied a valid result cannot cause
 * the client to export a root or enter application negotiation. */
static void malformed_results(struct wd_security_tls_server* profile, const struct wd_security_pin* pin) {
    const unsigned char valid[] = {'W', 'D', 'S', 'C', 1, 0, 2, 0, 16, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    for (size_t i = 0; i < WD_SECURITY_TCP_HEADER_WIRE_SIZE + 1u; ++i)
    {
        struct wd_security_tls *c, *s;
        connect_pair(profile, pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
        struct wd_security_auth* a = NULL;
        WD_TEST_CHECK(!wd_security_auth_client_create(&a, c, password, sizeof(password) - 1u, 100));
        WD_TEST_CHECK(step(a, 100) == -EAGAIN);
        while (wd_security_tls_output_pending(c))
            pump(c, s);
        unsigned char raw[sizeof(valid)];
        memcpy(raw, valid, sizeof(raw));
        size_t n = sizeof(raw);
        if (i == WD_SECURITY_TCP_HEADER_WIRE_SIZE)
            --n;
        else
            raw[i] ^= i == 8 ? 0x10u : 0x80u;
        WD_TEST_CHECK(wd_security_tls_write(s, raw, n) == (ssize_t)n);
        while (wd_security_tls_output_pending(s))
            pump(s, c);
        int rc = step(a, 100);
        if (i == WD_SECURITY_TCP_HEADER_WIRE_SIZE)
        {
            WD_TEST_CHECK(rc == -EAGAIN);
            rc = step(a, wd_security_auth_deadline(a));
            WD_TEST_CHECK(rc == -ETIMEDOUT);
        }
        else
            WD_TEST_CHECK(rc == -EPROTO);
        reject_unauthed(a);
        wd_security_auth_destroy(a);
        wd_security_tls_destroy(c);
        wd_security_tls_destroy(s);
    }
}

/* Fill all job slots, then cancel and reuse them repeatedly. Completed and
 * abandoned tickets must not alias later submissions. No reduced limits. */
static void cancellation_churn(struct wd_security_backend* backend, const struct wd_security_credential* credential) {
    struct wd_security_auth_pool* p = make_pool(backend, credential);
    enum { count = WD_SECURITY_AUTH_WORKERS + WD_SECURITY_AUTH_PENDING_ENTRIES };
    uint64_t tickets[count], last = 0;
    for (unsigned int round = 0; round < 24; ++round)
    {
        uint64_t now = 100u + (uint64_t)round * WD_SECURITY_AUTH_GLOBAL_REFILL_MS * WD_SECURITY_AUTH_GLOBAL_BURST;
        for (unsigned int i = 0; i < count; ++i)
        {
            WD_TEST_CHECK(!submit(p, round * count + i + 1u, now, &tickets[i]) && tickets[i] > last);
            last = tickets[i];
        }
        uint64_t extra = 0;
        WD_TEST_CHECK(submit(p, 10000u, now, &extra) == -EAGAIN && !extra);
        for (unsigned int i = 0; i < count - 1u; ++i)
        {
            wd_security_auth_pool_cancel(p, tickets[i]);
            wd_security_auth_pool_cancel(p, tickets[i]);
            enum wd_security_password_result result;
            WD_TEST_CHECK(wd_security_auth_pool_take(p, tickets[i], &result) == -ENOENT);
        }
        take(p, tickets[count - 1u], WD_SECURITY_PASSWORD_MATCH);
        /* Running cancelled jobs may still own memory. Wait for retirement,
         * not just for their tickets to become inaccessible. */
        struct wd_security_auth_metrics m;
        for (unsigned int i = 0; i < 100; ++i)
        {
            wd_security_auth_pool_get_metrics(p, &m);
            WD_TEST_CHECK(m.running <= WD_SECURITY_AUTH_WORKERS && m.running <= m.occupied);
            if (!m.occupied)
                break;
            struct pollfd fd = {.fd = wd_security_auth_pool_fd(p), .events = POLLIN};
            WD_TEST_CHECK(poll(&fd, 1, 100) >= 0);
            wd_security_auth_pool_drain(p);
        }
        WD_TEST_CHECK(!m.occupied && m.cancelled == (uint64_t)(round + 1u) * (count - 1u));
        WD_TEST_CHECK(m.queue_full == round + 1u);
        for (unsigned int i = 0; i < count; ++i)
        {
            enum wd_security_password_result result;
            WD_TEST_CHECK(wd_security_auth_pool_take(p, tickets[i], &result) == -ENOENT);
        }
    }
    wd_security_auth_pool_destroy(p);
}

/* Validate the dedicated mapping without inspecting freed storage. Linux
 * exposes the DONTDUMP flag in smaps when procfs is available. */
static void memory_test(void) {
    unsigned char* memory = wd_security_secret_alloc(4096);
    WD_TEST_CHECK(memory);
    for (size_t i = 0; i < 4096; ++i)
        WD_TEST_CHECK(memory[i] == 0);
    memset(memory, 0xa5, 4096);
    FILE* maps = fopen("/proc/self/smaps", "r");
    if (maps)
    {
        char line[1024];
        int  in_mapping = 0, found = 0;
        while (fgets(line, sizeof(line), maps))
        {
            uintptr_t first, last;
            if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR, &first, &last) == 2)
                in_mapping = (uintptr_t)memory >= first && (uintptr_t)memory < last;
            if (in_mapping && !strncmp(line, "VmFlags:", 8))
            {
                WD_TEST_CHECK(strstr(line, " dd ") || strstr(line, " dd\n"));
                found = 1;
                break;
            }
        }
        fclose(maps);
        WD_TEST_CHECK(found);
    }
    wd_security_secret_free(memory, 4096);
    WD_TEST_CHECK(!wd_security_secret_alloc(0));
}

int main(void) {
    memory_test();
    struct wd_security_backend*   backend = NULL;
    struct wd_security_credential credential;
    WD_TEST_CHECK(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK);
    WD_TEST_CHECK(wd_security_credential_parse(verifier, sizeof(verifier) - 1u, &credential) == 0);
    pool_tests(backend, &credential);
    cancellation_churn(backend, &credential);
    struct wd_security_auth_pool* pool = make_pool(backend, &credential);
    char                          temp[PATH_MAX];
    wd_test_security_temp(temp, sizeof(temp), "wd-auth");
    int root = wd_security_storage_open_path(temp, 0);
    WD_TEST_CHECK(root >= 0 && wd_security_identity_init(root) == 0);
    EVP_PKEY* key  = NULL;
    X509*     cert = NULL;
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) == 0);
    struct wd_security_pin pin;
    WD_TEST_CHECK(wd_security_certificate_pin(cert, &pin) == 0);
    struct wd_security_tls_server* profile = NULL;
    WD_TEST_CHECK(wd_security_tls_server_create(&profile, key, cert) == 0);
    unsigned char sid[WD_SECURITY_SID_BYTES], next[WD_SECURITY_SID_BYTES];
    auth_pair(profile, &pin, pool, password, sizeof(password) - 1u, 1, 1, sid);
    auth_pair(profile, &pin, pool, password, sizeof(password) - 1u, 1, 1, next);
    WD_TEST_CHECK(memcmp(sid, next, sizeof(sid)) != 0);
    auth_pair(profile, &pin, pool, (const unsigned char*)"wrong", 5, 2, 0, next);
    /* Exhaust the remaining source budget and check generic AUTH_FAIL. */
    for (unsigned int i = 2; i < WD_SECURITY_AUTH_SOURCE_BURST; ++i)
        auth_pair(profile, &pin, pool, password, sizeof(password) - 1u, 1, 1, next);
    auth_pair(profile, &pin, pool, password, sizeof(password) - 1u, 1, 0, next);
    saturated_auth(profile, &pin, backend, &credential);
    malformed_matrix(profile, &pin, pool);
    malformed_results(profile, &pin);
    /* Wire examples, independent of encoder. */
    unsigned char raw[] = {'W', 'D', 'S', 'C', 1, 0, 1, 0, 3, 0, 0, 0, 1, 0, 'x'};
    malformed(profile, &pin, pool, raw, 5, -ETIMEDOUT);
    raw[0] = 'X';
    malformed(profile, &pin, pool, raw, sizeof(raw), -EPROTO);
    raw[0] = 'W';
    raw[4] = 2;
    malformed(profile, &pin, pool, raw, sizeof(raw), -EPROTO);
    raw[4] = 1;
    raw[6] = 2;
    malformed(profile, &pin, pool, raw, sizeof(raw), -EPROTO);
    raw[6]  = 1;
    raw[12] = 2;
    malformed(profile, &pin, pool, raw, sizeof(raw), -EPROTO);
    raw[12] = 1;
    raw[14] = 0;
    malformed(profile, &pin, pool, raw, sizeof(raw), -EPROTO);
    raw[14] = 'x';
    raw[9]  = 0xff;
    malformed(profile, &pin, pool, raw, sizeof(raw), -EPROTO);
    struct wd_security_tls *c, *s;
    /* Cancel after a complete request enters the worker pool. A result
     * arriving after timeout must never authorize this connection. */
    connect_pair(profile, &pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    struct wd_security_auth *a = NULL, *client = NULL;
    WD_TEST_CHECK(wd_security_auth_server_create(&a, s, pool, 42, 100) == 0);
    WD_TEST_CHECK(wd_security_auth_client_create(&client, c, password, sizeof(password) - 1u, 100) == 0);
    WD_TEST_CHECK(step(client, 100) == -EAGAIN);
    while (wd_security_tls_output_pending(c))
        pump(c, s);
    WD_TEST_CHECK(wd_security_auth_step(a, 100) == 0); /* header */
    WD_TEST_CHECK(wd_security_auth_step(a, 100) == 0); /* enqueue */
    WD_TEST_CHECK(wd_security_auth_state(a) == WD_SECURITY_AUTH_VERIFYING);
    WD_TEST_CHECK(step(a, wd_security_auth_deadline(a)) == -ETIMEDOUT);
    reject_unauthed(a);
    WD_TEST_CHECK(step(a, 100) == -ETIMEDOUT);
    wd_security_auth_destroy(a);
    wd_security_auth_destroy(client);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
    connect_pair(profile, &pin, WD_SECURITY_CHANNEL_VIDEO, &c, &s);
    a = NULL;
    WD_TEST_CHECK(wd_security_auth_server_create(&a, s, pool, 1, 100) < 0 && !a);
    WD_TEST_CHECK(wd_security_auth_client_create(&a, c, password, sizeof(password) - 1u, 100) < 0 && !a);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
    wd_security_tls_server_destroy(profile);
    EVP_PKEY_free(key);
    X509_free(cert);
    wd_security_auth_pool_destroy(pool);
    wd_security_credential_clear(&credential);
    wd_security_backend_destroy(backend);
    int identity = wd_security_storage_open_dir(root, "identity");
    WD_TEST_CHECK(identity >= 0 && unlinkat(identity, "server-key.pem", 0) == 0 && unlinkat(identity, "server-cert.pem", 0) == 0);
    close(identity);
    WD_TEST_CHECK(unlinkat(root, "identity", AT_REMOVEDIR) == 0);
    unlinkat(root, ".lock", 0);
    close(root);
    WD_TEST_CHECK(rmdir(temp) == 0);
    return 0;
}
