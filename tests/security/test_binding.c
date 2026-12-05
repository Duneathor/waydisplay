#define _GNU_SOURCE
#include "test_temp.h"
#include "wd_security_binding.h"
#include "wd_security_rekey.h"
#include "wd_security_storage.h"
#include "wd_security_udp.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

static void hex(const char* text, unsigned char* bytes, size_t length) {
    WD_TEST_CHECK(strlen(text) == length * 2u);
    for (size_t i = 0; i < length; ++i)
    {
        unsigned int value = 0;
        WD_TEST_CHECK(sscanf(text + 2u * i, "%2x", &value) == 1);
        bytes[i] = (unsigned char)value;
    }
}
static void expect(const unsigned char* bytes, size_t length, const char* text) {
    unsigned char wanted[128];
    WD_TEST_CHECK(length <= sizeof(wanted));
    hex(text, wanted, length);
    WD_TEST_CHECK(!memcmp(bytes, wanted, length));
}
static void vectors(const struct wd_security_backend* backend) {
    unsigned char                   root[WD_SECURITY_SHA384_BYTES], aux[WD_SECURITY_SHA384_BYTES], key[WD_SECURITY_SHA384_BYTES];
    unsigned char                   proof[WD_SECURITY_SHA384_BYTES];
    struct wd_security_bind_ok_wire binding = {.channel_class = WD_SECURITY_CHANNEL_VIDEO, .instance_le = {7}};
    for (size_t i = 0; i < sizeof(root); ++i)
    {
        root[i] = (unsigned char)i;
        aux[i]  = (unsigned char)(i + 48u);
    }
    for (size_t i = 0; i < sizeof(binding.sid); ++i)
        binding.sid[i] = (unsigned char)(0xa0u + i);
    WD_TEST_CHECK(!wd_security_kdf_binding(backend, root, binding.sid, key));
    expect(key, sizeof(key), "8f19c318cef5fb9c779590e96e814cf8ef2745e3db6b96d1ff7e3f3575d53afe648e190d864099e6dd3459f15647d4eb");
    WD_TEST_CHECK(!wd_security_kdf_proof(backend, key, &binding, aux, proof));
    expect(proof, sizeof(proof), "d106ed0ac52c15b577e1fe58dcbc1f4bf9b8791aec69995c8ca0275de13bd626c6a39aa88785ee57a45ff8508a0ef01b");
    static const struct {
        enum wd_security_udp_domain domain;
        enum wd_security_direction  direction;
        uint32_t                    epoch;
        uint64_t                    packet;
        const char*                 key;
        const char*                 iv;
        const char*                 nonce;
    } cases[] = {
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, 0,
         "8c94909dc7cd3453caf9a061dbef0d21531d8ebebbe7708470bb2e564be3c12e", "3c90cd660390ea7223c13e00", "3c90cd660390ea7223c13e00"},
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_CLIENT_TO_SERVER, 0, 0,
         "2b8b450e56510d06ef2c73630e44a6334902e821af43eb0a29a38fb7de1e8dcf", "2ef90fbee16b66c77e497b4a", "2ef90fbee16b66c77e497b4a"},
        {WD_SECURITY_UDP_DOMAIN_MTU, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, 0,
         "3f67072849ee04a5442ca5ab23d6ce021e695af1efaaf219983aaa4ebce47ac8", "5eccae0c4c3e3d0a0a1e9327", "5eccae0c4c3e3d0a0a1e9327"},
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 1, 0,
         "a15db546ef45968aeaff609e0169961215fb8f20e319b791e4cddf9c5b49f0a5", "0fba4d164cea331495943113", "0fba4d164cea331495943113"},
        {WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 1, UINT64_C(0x0102030405060708),
         "a15db546ef45968aeaff609e0169961215fb8f20e319b791e4cddf9c5b49f0a5", "0fba4d164cea331495943113", "0fba4d1644ed351191973312"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        struct wd_security_udp_material m;
        unsigned char                   nonce[WD_SECURITY_UDP_NONCE_BYTES];
        WD_TEST_CHECK(!wd_security_kdf_udp(backend, root, binding.sid, cases[i].domain, cases[i].direction, cases[i].epoch, &m));
        expect(m.key, sizeof(m.key), cases[i].key);
        expect(m.iv, sizeof(m.iv), cases[i].iv);
        wd_security_kdf_nonce(&m, cases[i].packet, nonce);
        expect(nonce, sizeof(nonce), cases[i].nonce);
        wd_security_udp_material_clear(&m);
        const struct wd_security_udp_material zero = {0};
        WD_TEST_CHECK(!memcmp(&m, &zero, sizeof(m)));
        memset(&m, 0xa5, sizeof(m));
        WD_TEST_CHECK(wd_security_kdf_udp(backend, root, binding.sid, 0, cases[i].direction, 0, &m) == -EINVAL);
        WD_TEST_CHECK(!memcmp(&m, &zero, sizeof(m)));
    }
}
struct tls_pair {
    struct wd_security_tls *c, *s;
};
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
static struct tls_pair pair(struct wd_security_tls_server* profile, const struct wd_security_pin* pin,
                            enum wd_security_channel_class channel) {
    struct tls_pair p = {0};
    WD_TEST_CHECK(!wd_security_tls_connect(&p.c, channel, pin, 100));
    WD_TEST_CHECK(!wd_security_tls_accept(&p.s, profile, 100));
    int cr = -EAGAIN, sr = -EAGAIN;
    for (unsigned int i = 0; i < 10000; ++i)
    {
        if (cr == -EAGAIN)
            cr = wd_security_tls_handshake(p.c, 100);
        pump(p.c, p.s);
        if (sr == -EAGAIN)
            sr = wd_security_tls_handshake(p.s, 100);
        pump(p.s, p.c);
        WD_TEST_CHECK((cr == 1 || cr == -EAGAIN) && (sr == 1 || sr == -EAGAIN));
        if (cr == 1 && sr == 1)
            return p;
    }
    WD_TEST_CHECK(0);
    return p;
}
static void pair_free(struct tls_pair p) {
    wd_security_tls_destroy(p.c);
    wd_security_tls_destroy(p.s);
}
struct session {
    struct tls_pair          tls;
    struct wd_security_auth *ca, *sa;
    struct wd_security_keys *ck, *sk;
};
static struct session authenticate(struct wd_security_tls_server* profile, const struct wd_security_pin* pin,
                                   struct wd_security_auth_pool* pool, struct wd_security_backend* backend, uint32_t peer) {
    struct session s         = {0};
    s.tls                    = pair(profile, pin, WD_SECURITY_CHANNEL_CONTROL);
    const unsigned char pw[] = "password";
    WD_TEST_CHECK(!wd_security_auth_client_create(&s.ca, s.tls.c, pw, sizeof(pw) - 1u, 100));
    WD_TEST_CHECK(!wd_security_auth_server_create(&s.sa, s.tls.s, pool, peer, 100));
    WD_TEST_CHECK(wd_security_keys_create(&s.ck, backend, s.ca) == -EACCES && !s.ck);
    WD_TEST_CHECK(wd_security_keys_create(&s.sk, backend, s.sa) == -EACCES && !s.sk);
    int cr = -EAGAIN, sr = -EAGAIN;
    for (unsigned int i = 0; i < 10000; ++i)
    {
        if (cr != 1)
            cr = wd_security_auth_step(s.ca, 100);
        pump(s.tls.c, s.tls.s);
        if (sr != 1)
            sr = wd_security_auth_step(s.sa, 100);
        pump(s.tls.s, s.tls.c);
        WD_TEST_CHECK(cr >= 0 || cr == -EAGAIN);
        WD_TEST_CHECK(sr >= 0 || sr == -EAGAIN);
        if (cr == 1 && sr == 1)
            break;
        if (wd_security_auth_state(s.sa) == WD_SECURITY_AUTH_VERIFYING)
        {
            struct pollfd fd = {.fd = wd_security_auth_pool_fd(pool), .events = POLLIN};
            WD_TEST_CHECK(poll(&fd, 1, 100) >= 0);
            wd_security_auth_pool_drain(pool);
        }
    }
    WD_TEST_CHECK(cr == 1 && sr == 1);
    WD_TEST_CHECK(!wd_security_keys_create(&s.ck, backend, s.ca));
    WD_TEST_CHECK(!wd_security_keys_create(&s.sk, backend, s.sa));
    struct wd_security_keys* duplicate = NULL;
    WD_TEST_CHECK(wd_security_keys_create(&duplicate, backend, s.ca) < 0 && !duplicate);
    for (int i = WD_SECURITY_CHANNEL_INPUT; i <= WD_SECURITY_CHANNEL_AUDIO; ++i)
    {
        WD_TEST_CHECK(!wd_security_keys_allow(s.ck, (enum wd_security_channel_class)i, 1));
        WD_TEST_CHECK(!wd_security_keys_allow(s.sk, (enum wd_security_channel_class)i, 1));
    }
    return s;
}
static void session_free(struct session s) {
    wd_security_keys_destroy(s.ck);
    wd_security_keys_destroy(s.sk);
    wd_security_auth_destroy(s.ca);
    wd_security_auth_destroy(s.sa);
    pair_free(s.tls);
}
struct candidate {
    struct tls_pair             tls;
    struct wd_security_binding *c, *s;
};
static int drive(struct wd_security_binding* b) {
    int rc;
    do
    {
        rc = wd_security_binding_step(b, 100);
    } while (!rc);
    return rc;
}
static void flush(struct wd_security_tls* from, struct wd_security_tls* to) {
    while (wd_security_tls_output_pending(from))
        pump(from, to);
}
static struct candidate candidate(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct session* session,
                                  enum wd_security_channel_class channel) {
    struct candidate b = {0};
    b.tls              = pair(profile, pin, channel);
    WD_TEST_CHECK(!wd_security_binding_create(&b.c, session->ck, b.tls.c, 100));
    WD_TEST_CHECK(!wd_security_binding_create(&b.s, session->sk, b.tls.s, 100));
    struct wd_security_binding* dup = NULL;
    WD_TEST_CHECK(wd_security_binding_create(&dup, session->sk, b.tls.s, 100) < 0 && !dup);
    WD_TEST_CHECK(!wd_security_binding_current(b.c) && !wd_security_binding_current(b.s));
    WD_TEST_CHECK(wd_security_binding_commit(b.s, 100) == -EINVAL);
    WD_TEST_CHECK(drive(b.c) == -EAGAIN);
    flush(b.tls.c, b.tls.s);
    WD_TEST_CHECK(drive(b.s) == 2 && !wd_security_binding_current(b.s));
    WD_TEST_CHECK(wd_security_binding_instance(b.c) == wd_security_binding_instance(b.s));
    return b;
}
static void complete(struct candidate* b) {
    WD_TEST_CHECK(!wd_security_binding_commit(b->s, 100));
    WD_TEST_CHECK(!wd_security_binding_current(b->s));
    WD_TEST_CHECK(drive(b->s) == 1 && wd_security_binding_current(b->s));
    /* Application data follows BIND_OK; binding parser must leave it alone. */
    const char msg[] = "hello";
    char       got[sizeof(msg)];
    WD_TEST_CHECK(wd_security_tls_write(b->tls.s, msg, sizeof(msg)) == (ssize_t)sizeof(msg));
    flush(b->tls.s, b->tls.c);
    WD_TEST_CHECK(drive(b->c) == 2 && !wd_security_binding_current(b->c));
    WD_TEST_CHECK(!wd_security_binding_commit(b->c, 100) && wd_security_binding_current(b->c));
    WD_TEST_CHECK(wd_security_tls_read(b->tls.c, got, sizeof(got)) == (ssize_t)sizeof(got));
    WD_TEST_CHECK(!memcmp(msg, got, sizeof(msg)));
}
static void candidate_free(struct candidate b) {
    wd_security_binding_destroy(b.c);
    wd_security_binding_destroy(b.s);
    pair_free(b.tls);
}
#define REQUEST_SIZE (WD_SECURITY_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_security_bind_request_wire))
static void replay_tests(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct session* s,
                         struct session* other) {
    struct tls_pair             p      = pair(profile, pin, WD_SECURITY_CHANNEL_VIDEO);
    struct wd_security_binding* client = NULL;
    WD_TEST_CHECK(!wd_security_binding_create(&client, s->ck, p.c, 100));
    WD_TEST_CHECK(drive(client) == -EAGAIN);
    flush(p.c, p.s);
    unsigned char raw[REQUEST_SIZE];
    WD_TEST_CHECK(wd_security_tls_read(p.s, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
    /* Proof was never committed; sequence high water alone cannot reject it.
     * Replay on a fresh TLS, same class/sid/instance, must fail exporter proof. */
    for (unsigned int i = 0; i < 5; ++i)
    {
        struct tls_pair             q      = pair(profile, pin, i == 1 ? WD_SECURITY_CHANNEL_AUDIO : WD_SECURITY_CHANNEL_VIDEO);
        struct wd_security_binding* server = NULL;
        WD_TEST_CHECK(!wd_security_binding_create(&server, i == 2 ? other->sk : s->sk, q.s, 100));
        unsigned char data[REQUEST_SIZE];
        memcpy(data, raw, sizeof(data));
        if (i == 3)
            memset(data + WD_SECURITY_TCP_HEADER_WIRE_SIZE + WD_SECURITY_SID_BYTES + 1u, 0, 8);
        if (i == 4)
            data[8] ^= 1u;
        WD_TEST_CHECK(wd_security_tls_write(q.c, data, sizeof(data)) == (ssize_t)sizeof(data));
        flush(q.c, q.s);
        WD_TEST_CHECK(drive(server) == (i == 4 ? -EPROTO : -EACCES));
        WD_TEST_CHECK(!wd_security_binding_current(server));
        wd_security_binding_destroy(server);
        pair_free(q);
    }
    wd_security_binding_destroy(client);
    pair_free(p);
}
static void invalid_same_tls(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct session* s) {
    /* Mutate a proof without changing its actual TLS exporter. */
    struct tls_pair             p      = pair(profile, pin, WD_SECURITY_CHANNEL_VIDEO);
    struct wd_security_binding *client = NULL, *server = NULL;
    WD_TEST_CHECK(!wd_security_binding_create(&client, s->ck, p.c, 100));
    WD_TEST_CHECK(drive(client) == -EAGAIN);
    flush(p.c, p.s);
    unsigned char raw[REQUEST_SIZE];
    WD_TEST_CHECK(wd_security_tls_read(p.s, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
    raw[sizeof(raw) - 1u] ^= 1u;
    WD_TEST_CHECK(!wd_security_binding_create(&server, s->sk, p.s, 100));
    WD_TEST_CHECK(wd_security_tls_write(p.c, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
    flush(p.c, p.s);
    WD_TEST_CHECK(drive(server) == -EACCES);
    wd_security_binding_destroy(client);
    wd_security_binding_destroy(server);
    pair_free(p);
    /* Reject a valid TLS record containing an acknowledgement for the wrong instance. */
    struct candidate b = candidate(profile, pin, s, WD_SECURITY_CHANNEL_AUDIO);
    unsigned char    ack[WD_SECURITY_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_security_bind_ok_wire)] = {'W', 'D', 'S', 'C', 1, 0,
                                                                                                        5,   0,   25,  0,   0, 0};
    WD_TEST_CHECK(!wd_security_auth_sid(s->sa, ack + WD_SECURITY_TCP_HEADER_WIRE_SIZE));
    ack[WD_SECURITY_TCP_HEADER_WIRE_SIZE + WD_SECURITY_SID_BYTES] = WD_SECURITY_CHANNEL_AUDIO;
    /* All-zero instance is never the issued nonzero instance. */
    WD_TEST_CHECK(wd_security_tls_write(b.tls.s, ack, sizeof(ack)) == (ssize_t)sizeof(ack));
    flush(b.tls.s, b.tls.c);
    WD_TEST_CHECK(drive(b.c) == -EACCES && !wd_security_binding_current(b.c));
    candidate_free(b);
    WD_TEST_CHECK(!wd_security_keys_allow(s->sk, WD_SECURITY_CHANNEL_VIDEO, 0));
    p      = pair(profile, pin, WD_SECURITY_CHANNEL_VIDEO);
    server = NULL;
    WD_TEST_CHECK(wd_security_binding_create(&server, s->sk, p.s, 100) == -EACCES && !server);
    pair_free(p);
    WD_TEST_CHECK(!wd_security_keys_allow(s->sk, WD_SECURITY_CHANNEL_VIDEO, 1));
}
/* Mutate each byte of an otherwise valid request on its original TLS
 * connection. A fresh exporter is NOT the reason these proofs fail. An
 * already-authorized channel must survive all rejected replacements. */
static void binding_mutations(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, struct session* s) {
    struct candidate current = candidate(profile, pin, s, WD_SECURITY_CHANNEL_SELECTION);
    complete(&current);
    for (size_t i = 0; i < REQUEST_SIZE; ++i)
    {
        struct tls_pair             p      = pair(profile, pin, WD_SECURITY_CHANNEL_SELECTION);
        struct wd_security_binding *client = NULL, *server = NULL;
        WD_TEST_CHECK(!wd_security_binding_create(&client, s->ck, p.c, 100));
        WD_TEST_CHECK(drive(client) == -EAGAIN);
        flush(p.c, p.s);
        unsigned char raw[REQUEST_SIZE];
        WD_TEST_CHECK(wd_security_tls_read(p.s, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
        raw[i] ^= 0x80u;
        WD_TEST_CHECK(!wd_security_binding_create(&server, s->sk, p.s, 100));
        WD_TEST_CHECK(wd_security_tls_write(p.c, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
        flush(p.c, p.s);
        WD_TEST_CHECK(drive(server) == (i < WD_SECURITY_TCP_HEADER_WIRE_SIZE ? -EPROTO : -EACCES));
        WD_TEST_CHECK(wd_security_binding_commit(server, 100) == -EINVAL);
        WD_TEST_CHECK(!wd_security_binding_current(server) && wd_security_binding_current(current.s) &&
                      wd_security_binding_current(current.c));
        wd_security_binding_destroy(client);
        wd_security_binding_destroy(server);
        pair_free(p);
    }
    /* Revocation between proof verification and admission cannot be undone
     * by re-enabling the class. Nor can a committed but unsent ACK revive. */
    struct candidate pending = candidate(profile, pin, s, WD_SECURITY_CHANNEL_SELECTION);
    WD_TEST_CHECK(!wd_security_keys_allow(s->sk, WD_SECURITY_CHANNEL_SELECTION, 0));
    WD_TEST_CHECK(!wd_security_keys_allow(s->sk, WD_SECURITY_CHANNEL_SELECTION, 1));
    WD_TEST_CHECK(wd_security_binding_commit(pending.s, 100) == -EACCES);
    WD_TEST_CHECK(!wd_security_binding_current(current.s));
    candidate_free(pending);
    candidate_free(current);
    pending = candidate(profile, pin, s, WD_SECURITY_CHANNEL_SELECTION);
    WD_TEST_CHECK(!wd_security_binding_commit(pending.s, 100));
    WD_TEST_CHECK(!wd_security_keys_allow(s->sk, WD_SECURITY_CHANNEL_SELECTION, 0));
    WD_TEST_CHECK(!wd_security_keys_allow(s->sk, WD_SECURITY_CHANNEL_SELECTION, 1));
    WD_TEST_CHECK(drive(pending.s) == -EACCES && !wd_security_binding_current(pending.s));
    candidate_free(pending);
    current = candidate(profile, pin, s, WD_SECURITY_CHANNEL_SELECTION);
    complete(&current);
    candidate_free(current);
}
static void udp_claims(struct session* s, struct session* other) {
    struct wd_security_udp *tx = NULL, *rx = NULL, *foreign = NULL, *dup = NULL;
    WD_TEST_CHECK(!wd_security_udp_create(&tx, s->sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_UDP_SEAL, 100));
    WD_TEST_CHECK(!wd_security_udp_create(&rx, s->ck, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_UDP_OPEN, 100));
    WD_TEST_CHECK(!wd_security_udp_create(&foreign, other->ck, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_UDP_OPEN, 100));
    WD_TEST_CHECK(wd_security_udp_create(&dup, s->sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_UDP_SEAL, 100) == -EALREADY && !dup);
    uint8_t token[WD_SECURITY_PATH_TOKEN_BYTES] = {0}, wire[WD_SECURITY_PATH_TOKEN_BYTES + WD_SECURITY_UDP_OVERHEAD_BYTES],
            out[sizeof(token)];
    size_t  n;
    struct wd_security_udp_packet p;
    WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), wire, sizeof(wire), &n, 100));
    WD_TEST_CHECK(wd_security_udp_open(foreign, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MAIN_CHALLENGE), wire, n, out, sizeof(out), &n,
                                       &p, 100) == -EBADMSG);
    WD_TEST_CHECK(!wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MAIN_CHALLENGE), wire, sizeof(wire), out,
                                        sizeof(out), &n, &p, 100));
    WD_TEST_CHECK(n == sizeof(token) && !memcmp(out, token, n));
    wd_security_udp_destroy(tx);
    wd_security_udp_destroy(rx);
    wd_security_udp_destroy(foreign);
    WD_TEST_CHECK(wd_security_udp_create(&dup, s->sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_UDP_SEAL, 101) == -EALREADY && !dup);
    WD_TEST_CHECK(!wd_security_udp_create(&tx, s->sk, WD_SECURITY_UDP_DOMAIN_MTU, WD_SECURITY_UDP_SEAL, 100));
    WD_TEST_CHECK(!wd_security_udp_create(&rx, s->ck, WD_SECURITY_UDP_DOMAIN_MTU, WD_SECURITY_UDP_OPEN, 100));
    WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MTU_CHALLENGE, token, sizeof(token), wire, sizeof(wire), &n, 100));
    WD_TEST_CHECK(
        !wd_security_udp_open(rx, WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MTU_CHALLENGE), wire, n, out, sizeof(out), &n, &p, 100) &&
        p.number == 0);
    wd_security_udp_destroy(tx);
    wd_security_udp_destroy(rx);
}
/* Exercise all transition states with real session-derived GCM keys, an
 * explicit clock and adversarial delivery order. No mocked crypto. */
static void rekey_epochs(struct session* s) {
    struct wd_security_rekey          tx, rx;
    const enum wd_security_udp_domain domain = WD_SECURITY_UDP_DOMAIN_MTU;
    const enum wd_security_direction  dir    = WD_SECURITY_DIRECTION_CLIENT_TO_SERVER;
    const unsigned int                mask   = WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MTU_RESPONSE);
    const uint64_t                    now    = 100;
    WD_TEST_CHECK(!wd_security_rekey_init(&tx, s->ck, domain, dir, WD_SECURITY_UDP_SEAL, now));
    WD_TEST_CHECK(!wd_security_rekey_init(&rx, s->sk, domain, dir, WD_SECURITY_UDP_OPEN, now));
    WD_TEST_CHECK(!wd_security_rekey_grow(&rx, 1000000u));
    const size_t replay_capacity                     = wd_security_udp_replay_capacity(rx.current);
    uint8_t      token[WD_SECURITY_PATH_TOKEN_BYTES] = {0};
    uint8_t      old[3][WD_SECURITY_PATH_TOKEN_BYTES + WD_SECURITY_UDP_OVERHEAD_BYTES], wire[sizeof(old[0])], out[sizeof(token)];
    size_t       n;
    struct wd_security_udp_packet packet;
    for (size_t i = 0; i < 3; ++i)
        WD_TEST_CHECK(
            !wd_security_udp_seal(tx.current, WD_SECURITY_UDP_MTU_RESPONSE, token, sizeof(token), old[i], sizeof(old[i]), &n, now));
    WD_TEST_CHECK(!wd_security_rekey_open(&rx, mask, old[0], sizeof(old[0]), out, sizeof(out), &n, &packet, now));
    WD_TEST_CHECK(wd_security_rekey_receive(&tx, WD_SECURITY_MSG_REKEY_READY, 0, 1, now) == -EPROTO);
    WD_TEST_CHECK(wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_PREPARE, 0, 2, now) == -EPROTO);
    /* Receiver-driven rotation; soft idle age is an ordinary control wake. */
    uint64_t later = wd_security_udp_soft_deadline(rx.current);
    WD_TEST_CHECK(wd_security_rekey_service(&rx, later) == WD_SECURITY_MSG_REKEY_REQUEST);
    wd_security_rekey_sent(&rx, WD_SECURITY_MSG_REKEY_REQUEST);
    WD_TEST_CHECK(!wd_security_rekey_receive(&tx, WD_SECURITY_MSG_REKEY_REQUEST, 0, 0, later));
    WD_TEST_CHECK(wd_security_rekey_service(&tx, later) == WD_SECURITY_MSG_REKEY_PREPARE);
    wd_security_rekey_sent(&tx, WD_SECURITY_MSG_REKEY_PREPARE);
    WD_TEST_CHECK(!wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_PREPARE, 0, 1, later));
    struct wd_security_udp* prepared = rx.prepared;
    WD_TEST_CHECK(wd_security_udp_replay_capacity(prepared) == replay_capacity);
    WD_TEST_CHECK(!wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_PREPARE, 0, 1, later) && rx.prepared == prepared);
    WD_TEST_CHECK(wd_security_rekey_service(&rx, later) == WD_SECURITY_MSG_REKEY_READY);
    wd_security_rekey_sent(&rx, WD_SECURITY_MSG_REKEY_READY);
    WD_TEST_CHECK(!wd_security_rekey_receive(&tx, WD_SECURITY_MSG_REKEY_READY, 0, 1, later));
    WD_TEST_CHECK(tx.epoch == 1 && rx.epoch == 0 && rx.prepared == prepared);
    WD_TEST_CHECK(!wd_security_rekey_receive(&tx, WD_SECURITY_MSG_REKEY_READY, 0, 1, later));
    WD_TEST_CHECK(!wd_security_udp_seal(tx.current, WD_SECURITY_UDP_MTU_RESPONSE, token, sizeof(token), wire, sizeof(wire), &n, later));
    wire[sizeof(wire) - 1u] ^= 1u;
    WD_TEST_CHECK(wd_security_rekey_open(&rx, mask, wire, sizeof(wire), out, sizeof(out), &n, &packet, later) == -EBADMSG && rx.epoch == 0);
    wire[sizeof(wire) - 1u] ^= 1u;
    WD_TEST_CHECK(!wd_security_rekey_open(&rx, mask, wire, sizeof(wire), out, sizeof(out), &n, &packet, later));
    WD_TEST_CHECK(rx.epoch == 1 && packet.number == 0 && rx.current == prepared && rx.previous);
    WD_TEST_CHECK(wd_security_rekey_open(&rx, mask, wire, sizeof(wire), out, sizeof(out), &n, &packet, later) == -EALREADY);
    WD_TEST_CHECK(wd_security_rekey_open(&rx, mask, old[0], sizeof(old[0]), out, sizeof(out), &n, &packet, later) == -EALREADY);
    WD_TEST_CHECK(!wd_security_rekey_open(&rx, mask, old[1], sizeof(old[1]), out, sizeof(out), &n, &packet, later));
    WD_TEST_CHECK(packet.epoch == 0 && packet.number == 1);
    WD_TEST_CHECK(wd_security_rekey_service(&tx, later) == WD_SECURITY_MSG_REKEY_ACTIVATE);
    wd_security_rekey_sent(&tx, WD_SECURITY_MSG_REKEY_ACTIVATE);
    WD_TEST_CHECK(tx.deadline && tx.activation_queued);
    wd_security_rekey_activated(&tx);
    WD_TEST_CHECK(!tx.deadline);
    WD_TEST_CHECK(!wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_ACTIVATE, 0, 1, later));
    WD_TEST_CHECK(!wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_ACTIVATE, 0, 1, later));
    WD_TEST_CHECK(wd_security_rekey_open(&rx, mask, wire, sizeof(wire), out, sizeof(out), &n, &packet, later) == -EALREADY);
    WD_TEST_CHECK(wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_PREPARE, 0, 1, later) == -EPROTO);
    later += WD_SECURITY_UDP_PREVIOUS_EPOCH_GRACE_MS;
    WD_TEST_CHECK(wd_security_rekey_open(&rx, mask, old[2], sizeof(old[2]), out, sizeof(out), &n, &packet, later) == -EACCES &&
                  !rx.previous);
    /* Consecutive transitions; ACTIVATE first, then UDP. No old key recreation. */
    for (uint32_t epoch = 2; epoch <= 3; ++epoch)
    {
        tx.force = 1;
        WD_TEST_CHECK(wd_security_rekey_service(&tx, later) == WD_SECURITY_MSG_REKEY_PREPARE);
        wd_security_rekey_sent(&tx, WD_SECURITY_MSG_REKEY_PREPARE);
        WD_TEST_CHECK(!wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_PREPARE, epoch - 1u, epoch, later));
        wd_security_rekey_sent(&rx, WD_SECURITY_MSG_REKEY_READY);
        WD_TEST_CHECK(!wd_security_rekey_receive(&tx, WD_SECURITY_MSG_REKEY_READY, epoch - 1u, epoch, later));
        wd_security_rekey_sent(&tx, WD_SECURITY_MSG_REKEY_ACTIVATE);
        wd_security_rekey_activated(&tx);
        WD_TEST_CHECK(!wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_ACTIVATE, epoch - 1u, epoch, later));
        WD_TEST_CHECK(!wd_security_udp_seal(tx.current, WD_SECURITY_UDP_MTU_RESPONSE, token, sizeof(token), wire, sizeof(wire), &n, later));
        WD_TEST_CHECK(!wd_security_rekey_open(&rx, mask, wire, sizeof(wire), out, sizeof(out), &n, &packet, later));
        WD_TEST_CHECK(packet.epoch == epoch && packet.number == 0);
    }
    WD_TEST_CHECK(wd_security_rekey_receive(&rx, WD_SECURITY_MSG_REKEY_ACTIVATE, 0, 1, later) == -EPROTO);
    struct wd_security_udp* duplicate = NULL;
    WD_TEST_CHECK(wd_security_udp_install(&duplicate, s->ck, domain, WD_SECURITY_UDP_SEAL, 3, later) == -EALREADY && !duplicate);
    WD_TEST_CHECK(wd_security_udp_install(&duplicate, s->ck, domain, WD_SECURITY_UDP_SEAL, 5, later) == -EALREADY && !duplicate);
    tx.force = 1;
    WD_TEST_CHECK(wd_security_rekey_service(&tx, later) == WD_SECURITY_MSG_REKEY_PREPARE);
    WD_TEST_CHECK(wd_security_rekey_service(&tx, tx.deadline) == -ETIMEDOUT);
    wd_security_rekey_clear(&tx);
    wd_security_rekey_clear(&rx);
    WD_TEST_CHECK(wd_security_udp_install(&duplicate, s->ck, domain, WD_SECURITY_UDP_SEAL, 3, later) == -EALREADY && !duplicate);
}
int main(void) {
    struct wd_security_backend* backend = NULL;
    WD_TEST_CHECK(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK);
    vectors(backend);
    static const unsigned char verifier[] =
        "$argon2id$v=19$m=32,t=3,p=4$MDEyMzQ1Njc4OWFiY2RlZg$bZslpK/t+pHLC4TfFirzMeIMiyNjHAO/7JJGrU2I8uE";
    struct wd_security_credential credential;
    struct wd_security_auth_pool* pool = NULL;
    WD_TEST_CHECK(!wd_security_credential_parse(verifier, sizeof(verifier) - 1u, &credential));
    WD_TEST_CHECK(!wd_security_auth_pool_create(&pool, backend, &credential));
    char temp[PATH_MAX];
    wd_test_security_temp(temp, sizeof(temp), "wd-binding");
    int root = wd_security_storage_open_path(temp, 0);
    WD_TEST_CHECK(root >= 0 && !wd_security_identity_init(root));
    EVP_PKEY*                      key  = NULL;
    X509*                          cert = NULL;
    struct wd_security_pin         pin;
    struct wd_security_tls_server* profile = NULL;
    WD_TEST_CHECK(!wd_security_identity_load(root, &key, &cert));
    WD_TEST_CHECK(!wd_security_certificate_pin(cert, &pin));
    WD_TEST_CHECK(!wd_security_tls_server_create(&profile, key, cert));
    struct session s = authenticate(profile, &pin, pool, backend, 1), other = authenticate(profile, &pin, pool, backend, 2);
    struct wd_security_udp_material c, server, fresh;
    WD_TEST_CHECK(!wd_security_keys_udp(s.ck, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &c));
    WD_TEST_CHECK(!wd_security_keys_udp(s.sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &server));
    WD_TEST_CHECK(!wd_security_keys_udp(other.ck, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &fresh));
    WD_TEST_CHECK(!memcmp(&c, &server, sizeof(c)) && memcmp(&c, &fresh, sizeof(c)));
    udp_claims(&s, &other);
    rekey_epochs(&s);
    replay_tests(profile, &pin, &s, &other);
    invalid_same_tls(profile, &pin, &s);
    binding_mutations(profile, &pin, &s);
    for (int i = WD_SECURITY_CHANNEL_INPUT; i <= WD_SECURITY_CHANNEL_AUDIO; ++i)
    {
        struct candidate b = candidate(profile, &pin, &s, (enum wd_security_channel_class)i);
        complete(&b);
        candidate_free(b);
    }
    struct candidate old    = candidate(profile, &pin, &s, WD_SECURITY_CHANNEL_SELECTION);
    struct candidate newest = candidate(profile, &pin, &s, WD_SECURITY_CHANNEL_SELECTION);
    complete(&newest);
    WD_TEST_CHECK(wd_security_binding_commit(old.s, 100) == -ESTALE);
    candidate_free(old);
    struct candidate replacement = candidate(profile, &pin, &s, WD_SECURITY_CHANNEL_SELECTION);
    WD_TEST_CHECK(wd_security_binding_current(newest.s));
    complete(&replacement);
    WD_TEST_CHECK(!wd_security_binding_current(newest.s) && !wd_security_binding_current(newest.c));
    candidate_free(newest);
    WD_TEST_CHECK(!wd_security_keys_allow(s.sk, WD_SECURITY_CHANNEL_SELECTION, 0));
    WD_TEST_CHECK(!wd_security_keys_allow(s.sk, WD_SECURITY_CHANNEL_SELECTION, 1));
    WD_TEST_CHECK(!wd_security_binding_current(replacement.s));
    candidate_free(replacement);
    struct candidate timed = candidate(profile, &pin, &s, WD_SECURITY_CHANNEL_AUDIO);
    WD_TEST_CHECK(wd_security_binding_commit(timed.s, wd_security_binding_deadline(timed.s)) == -ETIMEDOUT);
    candidate_free(timed);
    struct candidate live = candidate(profile, &pin, &s, WD_SECURITY_CHANNEL_INPUT);
    complete(&live);
    struct wd_security_udp* revoked = NULL;
    WD_TEST_CHECK(!wd_security_udp_create(&revoked, s.sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_UDP_OPEN, 100));
    WD_TEST_CHECK(!wd_security_tls_input_eof(s.tls.s));
    WD_TEST_CHECK(wd_security_udp_budget(revoked, 100) == WD_SECURITY_UDP_BUDGET_HARD);
    wd_security_udp_destroy(revoked);
    WD_TEST_CHECK(!wd_security_binding_current(live.s));
    wd_security_auth_close(s.sa);
    WD_TEST_CHECK(wd_security_keys_udp(s.sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &server) == -EACCES);
    const struct wd_security_udp_material zero = {0};
    WD_TEST_CHECK(!memcmp(&server, &zero, sizeof(server)));
    wd_security_keys_close(s.ck);
    WD_TEST_CHECK(!wd_security_binding_current(live.c));
    candidate_free(live);
    session_free(s);
    session_free(other);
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
