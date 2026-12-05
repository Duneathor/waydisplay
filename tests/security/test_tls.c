#define _GNU_SOURCE
#include "test_temp.h"
#include "waydisplay/wd_config.h"
#include "wd_security_storage.h"
#include "wd_security_tls.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/err.h>
#include <string.h>
#include <unistd.h>

/* The test moves ciphertext only, deliberately fragmenting TLS records. */
static size_t pump(struct wd_security_tls* from, struct wd_security_tls* to, size_t chunk) {
    unsigned char buffer[4096];
    size_t        amount = wd_security_tls_output_pending(from);
    const size_t  space  = wd_security_tls_input_space(to);
    if (amount > space)
        amount = space;
    if (amount > chunk)
        amount = chunk;
    if (amount > sizeof(buffer))
        amount = sizeof(buffer);
    if (!amount)
        return 0;
    WD_TEST_CHECK(wd_security_tls_drain(from, buffer, amount) == (ssize_t)amount);
    WD_TEST_CHECK(wd_security_tls_feed(to, buffer, amount) == (ssize_t)amount);
    return amount;
}

static int handshake(struct wd_security_tls* client, struct wd_security_tls* server, size_t chunk) {
    int c = -EAGAIN, s = -EAGAIN;
    for (unsigned int i = 0; i < 20000; ++i)
    {
        if (c == -EAGAIN)
            c = wd_security_tls_handshake(client, 100);
        if (c != 1 && c != -EAGAIN)
            return 0;
        pump(client, server, chunk);
        if (s == -EAGAIN)
            s = wd_security_tls_handshake(server, 100);
        if (s != 1 && s != -EAGAIN)
            return 0;
        pump(server, client, chunk);
        if (c == 1 && s == 1)
            return 1;
    }
    return 0;
}

static void connected(struct wd_security_tls_server* profile, const struct wd_security_pin* pin, enum wd_security_channel_class channel,
                      struct wd_security_tls** client, struct wd_security_tls** server) {
    WD_TEST_CHECK(wd_security_tls_connect(client, channel, pin, 100) == 0);
    WD_TEST_CHECK(wd_security_tls_accept(server, profile, 100) == 0);
    unsigned char byte = 0;
    WD_TEST_CHECK(wd_security_tls_write(*client, &byte, 1) == -EAGAIN);
    WD_TEST_CHECK(wd_security_tls_read(*server, &byte, 1) == -EAGAIN);
    WD_TEST_CHECK(!wd_security_tls_channel(*client) && !wd_security_tls_channel(*server));
    WD_TEST_CHECK(handshake(*client, *server, 37));
    WD_TEST_CHECK(wd_security_tls_channel(*client) == channel && wd_security_tls_channel(*server) == channel);
    WD_TEST_CHECK(wd_security_tls_output_pending(*server) == 0); /* no tickets */
}

static void transfer(struct wd_security_tls* from, struct wd_security_tls* to) {
    unsigned char src[32768], dst[32768];
    for (size_t i = 0; i < sizeof(src); ++i)
        src[i] = (unsigned char)(i * 17u);
    size_t sent = 0, received = 0;
    for (unsigned int i = 0; i < 10000 && received < sizeof(src); ++i)
    {
        if (sent < sizeof(src))
        {
            ssize_t n = wd_security_tls_write(from, src + sent, sizeof(src) - sent);
            WD_TEST_CHECK(n > 0 || n == -EAGAIN);
            if (n > 0)
                sent += (size_t)n;
        }
        pump(from, to, 137);
        ssize_t n = wd_security_tls_read(to, dst + received, sizeof(dst) - received);
        WD_TEST_CHECK(n > 0 || n == -EAGAIN);
        if (n > 0)
            received += (size_t)n;
        pump(to, from, 137);
    }
    WD_TEST_CHECK(sent == sizeof(src) && received == sizeof(dst) && memcmp(src, dst, sizeof(src)) == 0);
}

static void rekey(struct wd_security_tls* client, struct wd_security_tls* server) {
    struct wd_security_tls_usage c, s;
    unsigned char                byte;
    wd_security_tls_get_usage(client, &c);
    wd_security_tls_get_usage(server, &s);
    WD_TEST_CHECK(c.sent == s.received && c.received == s.sent && c.sent > 0);
    struct wd_security_tls_metrics before, after, remote;
    wd_security_tls_get_metrics(client, &before);
    WD_TEST_CHECK(before.sent_records == c.sent && before.verified_channel != 0);
    WD_TEST_CHECK(!wd_security_tls_request_rekey(client));
    WD_TEST_CHECK(wd_security_tls_rekey_step(client, 101) == 1);
    WD_TEST_CHECK(wd_security_tls_rekey_deadline(client) == 101u + WD_SECURITY_TLS_REKEY_TIMEOUT_MS);
    for (unsigned int i = 0; i < 1000; ++i)
    {
        pump(client, server, 3);
        WD_TEST_CHECK(wd_security_tls_read(server, &byte, 1) == -EAGAIN);
        int rc = wd_security_tls_rekey_step(server, 102);
        WD_TEST_CHECK(rc == 0 || rc == 1 || rc == -EAGAIN);
        pump(server, client, 3);
        WD_TEST_CHECK(wd_security_tls_read(client, &byte, 1) == -EAGAIN);
        rc = wd_security_tls_rekey_step(client, 103);
        WD_TEST_CHECK(rc == 0 || rc == 1 || rc == -EAGAIN);
        wd_security_tls_get_usage(client, &c);
        wd_security_tls_get_usage(server, &s);
        if (c.receive_updates && s.receive_updates && c.send_updates && s.send_updates)
            break;
    }
    WD_TEST_CHECK(c.receive_updates == 1 && s.receive_updates == 1 && c.send_updates == 1 && s.send_updates == 1);
    WD_TEST_CHECK(c.sent == 0 && c.received == 0 && s.sent == 0 && s.received == 0);
    WD_TEST_CHECK(!wd_security_tls_rekey_deadline(client));
    WD_TEST_CHECK(wd_security_tls_write(client, "a", 1) == 1);
    while (pump(client, server, 4096))
    {
    }
    WD_TEST_CHECK(wd_security_tls_read(server, &byte, 1) == 1 && byte == 'a');
    wd_security_tls_get_usage(client, &c);
    wd_security_tls_get_usage(server, &s);
    WD_TEST_CHECK(c.sent == 1 && s.received == 1);
    wd_security_tls_get_metrics(client, &after);
    wd_security_tls_get_metrics(server, &remote);
    WD_TEST_CHECK(after.sent_records == before.sent_records + 2 && after.sent_updates == 1 && after.received_updates == 1);
    WD_TEST_CHECK(after.plaintext_written == before.plaintext_written + 1 && after.sent_records == remote.received_record_headers);
    WD_TEST_CHECK(after.plaintext_written == remote.plaintext_read);
}

static void close_clean(struct wd_security_tls* client, struct wd_security_tls* server) {
    unsigned char byte;
    WD_TEST_CHECK(wd_security_tls_shutdown(client) == -EAGAIN);
    while (pump(client, server, 4096))
    {
    }
    WD_TEST_CHECK(wd_security_tls_read(server, &byte, 1) == 0);
    WD_TEST_CHECK(wd_security_tls_write(server, &byte, 1) == -EPIPE);
    WD_TEST_CHECK(wd_security_tls_shutdown(server) == 1);
    while (pump(server, client, 4096))
    {
    }
    WD_TEST_CHECK(wd_security_tls_shutdown(client) == 1);
}

static void backpressure(struct wd_security_tls* client, struct wd_security_tls* server) {
    unsigned char data[16384];
    memset(data, 0xA5, sizeof(data));
    size_t total = 0;
    for (;;)
    {
        ssize_t rc = wd_security_tls_write(client, data, sizeof(data));
        if (rc == -EAGAIN)
            break;
        WD_TEST_CHECK(rc == (ssize_t)sizeof(data));
        total += (size_t)rc;
        WD_TEST_CHECK(total <= WD_SECURITY_TLS_PENDING_BYTES);
    }
    WD_TEST_CHECK(wd_security_tls_retry_operation(client) == WD_SECURITY_TLS_RETRY_NONE);
    WD_TEST_CHECK(wd_security_tls_output_pending(client) <= WD_SECURITY_TLS_PENDING_BYTES / 2u);
    unsigned char dst[16384];
    /* A full outbound BIO must not prevent processing inbound data. */
    WD_TEST_CHECK(wd_security_tls_write(server, "ping", 4) == 4);
    while (pump(server, client, 4096))
    {
    }
    WD_TEST_CHECK(wd_security_tls_read(client, dst, sizeof(dst)) == 4 && memcmp(dst, "ping", 4) == 0);
    size_t received = 0;
    int    pending  = 1;
    for (unsigned int i = 0; i < 10000; ++i)
    {
        pump(client, server, 4096);
        ssize_t n = wd_security_tls_read(server, dst, sizeof(dst));
        WD_TEST_CHECK(n > 0 || n == -EAGAIN);
        if (n > 0)
        {
            WD_TEST_CHECK(memcmp(dst, data, (size_t)n) == 0);
            received += (size_t)n;
        }
        if (pending)
        {
            n = wd_security_tls_write(client, data, sizeof(data));
            WD_TEST_CHECK(n == (ssize_t)sizeof(data) || n == -EAGAIN);
            if (n > 0)
            {
                total += (size_t)n;
                pending = 0;
            }
        }
        if (!pending && received == total)
            break;
    }
    WD_TEST_CHECK(!pending && total == received);
    WD_TEST_CHECK(wd_security_tls_retry_operation(client) == WD_SECURITY_TLS_RETRY_NONE);
}

/* Independent OpenSSL peer with deliberately incompatible ClientHello. */
static void reject_client(struct wd_security_tls_server* profile, const unsigned char* alpn, unsigned int len, const char* groups,
                          const char* suites, int version) {
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    WD_TEST_CHECK(ctx && SSL_CTX_set_min_proto_version(ctx, version) == 1 && SSL_CTX_set_max_proto_version(ctx, version) == 1 &&
                  SSL_CTX_set1_groups_list(ctx, groups) == 1 && SSL_CTX_set_ciphersuites(ctx, suites) == 1);
    SSL* raw      = SSL_new(ctx);
    BIO *internal = NULL, *external = NULL;
    WD_TEST_CHECK(raw && BIO_new_bio_pair(&internal, 0, &external, 0) == 1);
    SSL_set_bio(raw, internal, internal);
    SSL_set_connect_state(raw);
    if (len)
        WD_TEST_CHECK(SSL_set_alpn_protos(raw, alpn, len) == 0);
    struct wd_security_tls* server = NULL;
    WD_TEST_CHECK(wd_security_tls_accept(&server, profile, 100) == 0);
    int rejected = 0;
    for (unsigned int i = 0; i < 100; ++i)
    {
        ERR_clear_error();
        int rc = SSL_do_handshake(raw);
        if (rc != 1)
        {
            int e = SSL_get_error(raw, rc);
            WD_TEST_CHECK(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE);
        }
        unsigned char data[4096];
        while (BIO_ctrl_pending(external))
        {
            int n = BIO_read(external, data, sizeof(data));
            WD_TEST_CHECK(n > 0 && wd_security_tls_feed(server, data, (size_t)n) == n);
        }
        rc = wd_security_tls_handshake(server, 100);
        WD_TEST_CHECK(rc != 1);
        if (rc != -EAGAIN)
        {
            rejected = 1;
            break;
        }
        while (wd_security_tls_output_pending(server))
        {
            ssize_t n = wd_security_tls_drain(server, data, sizeof(data));
            WD_TEST_CHECK(n > 0 && BIO_write(external, data, (int)n) == n);
        }
    }
    WD_TEST_CHECK(rejected && !wd_security_tls_channel(server));
    wd_security_tls_destroy(server);
    SSL_free(raw);
    BIO_free(external);
    SSL_CTX_free(ctx);
}

/* Derive adversarial inputs from a genuine hybrid ClientHello. Record
 * truncation, malformed types and inconsistent lengths may fail immediately
 * or wait for missing bytes, but may never establish a verified channel. */
static void malformed_hello(struct wd_security_tls_server* profile, const struct wd_security_pin* pin) {
    struct wd_security_tls* c = NULL;
    WD_TEST_CHECK(!wd_security_tls_connect(&c, WD_SECURITY_CHANNEL_CONTROL, pin, 100));
    WD_TEST_CHECK(wd_security_tls_handshake(c, 100) == -EAGAIN);
    unsigned char hello[4096];
    ssize_t       n = wd_security_tls_drain(c, hello, sizeof(hello));
    WD_TEST_CHECK(n > 9 && !wd_security_tls_output_pending(c));
    wd_security_tls_destroy(c);
    const size_t cuts[] = {1, 2, 4, 5, 6, 8, (size_t)n / 2u, (size_t)n - 1u};
    for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); ++i)
    {
        struct wd_security_tls* server = NULL;
        WD_TEST_CHECK(!wd_security_tls_accept(&server, profile, 100));
        uint64_t deadline = wd_security_tls_deadline(server);
        /* Drip one byte at a time; no arrival may extend the deadline. */
        for (size_t j = 0; j < cuts[i]; ++j)
        {
            WD_TEST_CHECK(wd_security_tls_feed(server, hello + j, 1) == 1);
            WD_TEST_CHECK(wd_security_tls_handshake(server, 100u + j) == -EAGAIN);
            WD_TEST_CHECK(wd_security_tls_deadline(server) == deadline);
        }
        WD_TEST_CHECK(!wd_security_tls_channel(server));
        WD_TEST_CHECK(wd_security_tls_claim_auth(server, 1) == -EINVAL);
        WD_TEST_CHECK(wd_security_tls_handshake(server, deadline) == -ETIMEDOUT);
        WD_TEST_CHECK(wd_security_tls_feed(server, hello + cuts[i], (size_t)n - cuts[i]) < 0);
        WD_TEST_CHECK(wd_security_tls_handshake(server, 100) == -ETIMEDOUT);
        wd_security_tls_destroy(server);
    }
    for (unsigned int variant = 0; variant < 4; ++variant)
    {
        struct wd_security_tls* server = NULL;
        unsigned char           raw[sizeof(hello)];
        memcpy(raw, hello, (size_t)n);
        switch (variant)
        {
        case 0:
            raw[0] = 0xff;
            break; /* invalid record type */
        case 1:
            raw[3] = raw[4] = 0xff;
            break; /* oversized record */
        case 2:
            raw[5] = 0xff;
            break; /* invalid handshake type */
        case 3:
            raw[6] = raw[7] = raw[8] = 0xff;
            break; /* oversized handshake */
        }
        WD_TEST_CHECK(!wd_security_tls_accept(&server, profile, 100));
        WD_TEST_CHECK(wd_security_tls_feed(server, raw, (size_t)n) == n);
        int rc = wd_security_tls_handshake(server, 100);
        WD_TEST_CHECK(rc < 0 && !wd_security_tls_channel(server));
        if (rc == -EAGAIN)
            rc = wd_security_tls_handshake(server, wd_security_tls_deadline(server));
        WD_TEST_CHECK(rc < 0 && rc != -EAGAIN);
        unsigned char byte = 0xA5;
        WD_TEST_CHECK(wd_security_tls_read(server, &byte, 1) < 0 && byte == 0xA5);
        WD_TEST_CHECK(wd_security_tls_claim_auth(server, 1) == -EINVAL);
        wd_security_tls_destroy(server);
    }
    /* Shared immutable profile remains usable after all rejected handshakes. */
    struct wd_security_tls* server = NULL;
    connected(profile, pin, WD_SECURITY_CHANNEL_CONTROL, &c, &server);
    transfer(c, server);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(server);
}

static void record_ceiling(struct wd_security_tls_server* profile, const struct wd_security_pin* pin) {
    struct wd_security_tls *c = NULL, *s = NULL;
    connected(profile, pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    const uint64_t               ceiling = WD_SECURITY_TLS_REKEY_HARD_RECORDS - WD_SECURITY_TLS_REKEY_RECORD_RESERVE;
    const uint64_t               soft    = WD_SECURITY_TLS_REKEY_SOFT_RECORDS;
    struct wd_security_tls_usage cu, su;
    unsigned char                received;
    /* One byte per SSL write forces one real encrypted record. No mocked
     * counters or reduced policy thresholds. Keep the receive side in sync. */
    for (uint64_t i = 0; i < ceiling; ++i)
    {
        WD_TEST_CHECK(wd_security_tls_write(c, "x", 1) == 1);
        WD_TEST_CHECK(pump(c, s, 4096) > 0);
        WD_TEST_CHECK(wd_security_tls_read(s, &received, 1) == 1 && received == 'x');
        if (i + 1u == soft)
        {
            wd_security_tls_get_usage(c, &cu);
            wd_security_tls_get_usage(s, &su);
            WD_TEST_CHECK(cu.sent == soft && su.received == soft);
            /* Intentionally withhold servicing automatic rotation while
             * testing the hard guard. The ordinary service test below uses
             * actual automatic soft-threshold initiation on another TLS. */
        }
    }
    wd_security_tls_get_usage(c, &cu);
    wd_security_tls_get_usage(s, &su);
    WD_TEST_CHECK(cu.sent == ceiling && su.received == ceiling);
    WD_TEST_CHECK(wd_security_tls_write(c, "x", 1) == -EKEYEXPIRED);
    WD_TEST_CHECK(wd_security_tls_read(s, &received, 1) == -EKEYEXPIRED);
    WD_TEST_CHECK(!wd_security_tls_output_pending(c));
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
    connected(profile, pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    for (uint64_t i = 0; i < soft; ++i)
    {
        WD_TEST_CHECK(wd_security_tls_write(c, "x", 1) == 1);
        WD_TEST_CHECK(pump(c, s, 4096) > 0);
        WD_TEST_CHECK(wd_security_tls_read(s, &received, 1) == 1);
    }
    WD_TEST_CHECK(wd_security_tls_rekey_step(c, 101) == 1);
    wd_security_tls_get_usage(c, &cu);
    WD_TEST_CHECK(cu.send_updates == 1 && cu.sent == 0);
    while (pump(c, s, 4096))
    {
    }
    WD_TEST_CHECK(wd_security_tls_read(s, &received, 1) == -EAGAIN);
    WD_TEST_CHECK(wd_security_tls_rekey_step(s, 102) == 1);
    while (pump(s, c, 4096))
    {
    }
    WD_TEST_CHECK(wd_security_tls_read(c, &received, 1) == -EAGAIN);
    wd_security_tls_get_usage(c, &cu);
    wd_security_tls_get_usage(s, &su);
    WD_TEST_CHECK(cu.send_updates == 1 && cu.receive_updates == 1 && su.send_updates == 1 && su.receive_updates == 1);
    WD_TEST_CHECK(!cu.sent && !cu.received && !su.sent && !su.received);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
}

int main(int argc, char** argv) {
    char temp[PATH_MAX];
    wd_test_security_temp(temp, sizeof(temp), "wd-security-tls");
    int root = wd_security_storage_open_path(temp, 0);
    WD_TEST_CHECK(root >= 0 && wd_security_identity_init(root) == 0);
    EVP_PKEY* key  = NULL;
    X509*     cert = NULL;
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) == 0);
    struct wd_security_pin pin;
    WD_TEST_CHECK(wd_security_certificate_pin(cert, &pin) == 0);
    struct wd_security_tls_server* profile = NULL;
    WD_TEST_CHECK(wd_security_tls_server_create(&profile, key, cert) == 0);
    if (argc == 2 && !strcmp(argv[1], "--record-ceiling"))
    {
        record_ceiling(profile, &pin);
        goto cleanup;
    }
    WD_TEST_CHECK(argc == 1);
    struct wd_security_tls* c = NULL;
    struct wd_security_tls* s = NULL;
    for (int channel = WD_SECURITY_CHANNEL_CONTROL; channel <= WD_SECURITY_CHANNEL_AUDIO; ++channel)
    {
        connected(profile, &pin, (enum wd_security_channel_class)channel, &c, &s);
        transfer(c, s);
        transfer(s, c);
        rekey(c, s);
        transfer(c, s);
        transfer(s, c);
        backpressure(c, s);
        close_clean(c, s);
        wd_security_tls_destroy(c);
        wd_security_tls_destroy(s);
    }
    /* Simultaneous independent connections share one immutable listener
     * context; interleave AES and ChaCha handshakes to catch policy leakage. */
    struct wd_security_tls* clients[5] = {0};
    struct wd_security_tls* servers[5] = {0};
    int                     cstate[5] = {0}, sstate[5] = {0};
    for (int i = 0; i < 5; ++i)
    {
        WD_TEST_CHECK(wd_security_tls_connect(&clients[i], (enum wd_security_channel_class)(i + 1), &pin, 100) == 0);
        WD_TEST_CHECK(wd_security_tls_accept(&servers[i], profile, 100) == 0);
    }
    unsigned int complete = 0;
    for (unsigned int iteration = 0; iteration < 20000 && complete < 5; ++iteration)
    {
        complete = 0;
        for (int i = 0; i < 5; ++i)
        {
            if (cstate[i] != 1)
                cstate[i] = wd_security_tls_handshake(clients[i], 100);
            WD_TEST_CHECK(cstate[i] == 1 || cstate[i] == -EAGAIN);
            pump(clients[i], servers[i], 113);
            if (sstate[i] != 1)
                sstate[i] = wd_security_tls_handshake(servers[i], 100);
            WD_TEST_CHECK(sstate[i] == 1 || sstate[i] == -EAGAIN);
            pump(servers[i], clients[i], 113);
            if (cstate[i] == 1 && sstate[i] == 1)
                ++complete;
        }
    }
    WD_TEST_CHECK(complete == 5);
    for (int i = 0; i < 5; ++i)
    {
        WD_TEST_CHECK(wd_security_tls_channel(clients[i]) == (enum wd_security_channel_class)(i + 1));
        WD_TEST_CHECK(wd_security_tls_channel(servers[i]) == (enum wd_security_channel_class)(i + 1));
        wd_security_tls_destroy(clients[i]);
        wd_security_tls_destroy(servers[i]);
    }
    struct wd_security_pin wrong = pin;
    wrong.bytes[0] ^= 1u;
    WD_TEST_CHECK(wd_security_tls_connect(&c, WD_SECURITY_CHANNEL_CONTROL, &wrong, 100) == 0);
    WD_TEST_CHECK(wd_security_tls_accept(&s, profile, 100) == 0);
    WD_TEST_CHECK(!handshake(c, s, 37));
    WD_TEST_CHECK(!wd_security_tls_channel(c));
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
    WD_TEST_CHECK(wd_security_tls_accept(&s, profile, 100) == 0);
    WD_TEST_CHECK(wd_security_tls_handshake(s, 100) == -EAGAIN);
    WD_TEST_CHECK(wd_security_tls_deadline(s) == 100u + WD_SECURITY_HANDSHAKE_TIMEOUT_MS);
    WD_TEST_CHECK(wd_security_tls_handshake(s, wd_security_tls_deadline(s)) == -ETIMEDOUT);
    WD_TEST_CHECK(wd_security_tls_handshake(s, 100) == -ETIMEDOUT);
    wd_security_tls_destroy(s);

    connected(profile, &pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    WD_TEST_CHECK(!wd_security_tls_request_rekey(c));
    WD_TEST_CHECK(wd_security_tls_rekey_step(c, 100) == 1);
    WD_TEST_CHECK(wd_security_tls_rekey_step(c, 100 + WD_SECURITY_TLS_REKEY_TIMEOUT_MS) == -ETIMEDOUT);
    WD_TEST_CHECK(!wd_security_tls_channel(c));
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);

    /* Input BIO capacity is fixed even before completing a handshake. */
    WD_TEST_CHECK(wd_security_tls_accept(&s, profile, 100) == 0);
    size_t         cap  = WD_SECURITY_TLS_PENDING_BYTES / 2u;
    unsigned char* junk = calloc(1, cap + 1u);
    WD_TEST_CHECK(junk && wd_security_tls_input_space(s) == cap);
    WD_TEST_CHECK(wd_security_tls_feed(s, junk, cap + 1u) == (ssize_t)cap);
    WD_TEST_CHECK(wd_security_tls_feed(s, junk, 1) == -EAGAIN);
    free(junk);
    wd_security_tls_destroy(s);

    /* Corrupted records and unannounced TCP EOF cannot expose plaintext. */
    connected(profile, &pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    unsigned char bytes[4096], result[64];
    memset(result, 0xB3, sizeof(result));
    WD_TEST_CHECK(wd_security_tls_write(c, "secret", 6) == 6);
    ssize_t n = wd_security_tls_drain(c, bytes, sizeof(bytes));
    WD_TEST_CHECK(n > 16);
    bytes[n - 1] ^= 1u;
    WD_TEST_CHECK(wd_security_tls_feed(s, bytes, (size_t)n) == n);
    WD_TEST_CHECK(wd_security_tls_read(s, result, sizeof(result)) == -EPROTO);
    WD_TEST_CHECK(result[0] == 0xB3);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
    connected(profile, &pin, WD_SECURITY_CHANNEL_CONTROL, &c, &s);
    WD_TEST_CHECK(wd_security_tls_input_eof(s) == 0);
    WD_TEST_CHECK(wd_security_tls_read(s, result, sizeof(result)) == -EPROTO);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);

    malformed_hello(profile, &pin);
    const char*   name = WD_SECURITY_ALPN_CONTROL;
    unsigned char alpn[256];
    size_t        len = strlen(name);
    alpn[0]           = (unsigned char)len;
    memcpy(alpn + 1, name, len);
    const char* aes = "TLS_AES_256_GCM_SHA384";
    reject_client(profile, NULL, 0, "X25519MLKEM768", aes, TLS1_3_VERSION);
    reject_client(profile, alpn, (unsigned int)len + 1u, "X25519", aes, TLS1_3_VERSION);
    reject_client(profile, alpn, (unsigned int)len + 1u, "X25519MLKEM768", "TLS_CHACHA20_POLY1305_SHA256", TLS1_3_VERSION);
    reject_client(profile, alpn, (unsigned int)len + 1u, "X25519", aes, TLS1_2_VERSION);
    memcpy(alpn + len + 1u, alpn, len + 1u);
    reject_client(profile, alpn, (unsigned int)(2u * (len + 1u)), "X25519MLKEM768", aes, TLS1_3_VERSION);
    alpn[1] = 'x';
    reject_client(profile, alpn, (unsigned int)len + 1u, "X25519MLKEM768", aes, TLS1_3_VERSION);

cleanup:
    wd_security_tls_server_destroy(profile);
    EVP_PKEY_free(key);
    X509_free(cert);
    int identity = wd_security_storage_open_dir(root, "identity");
    WD_TEST_CHECK(identity >= 0 && unlinkat(identity, "server-key.pem", 0) == 0 && unlinkat(identity, "server-cert.pem", 0) == 0);
    close(identity);
    WD_TEST_CHECK(unlinkat(root, "identity", AT_REMOVEDIR) == 0);
    /* Provisioning may create its lock file; remove only that known file. */
    unlinkat(root, ".lock", 0);
    close(root);
    WD_TEST_CHECK(rmdir(temp) == 0);
    return 0;
}
