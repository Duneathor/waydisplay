#define _GNU_SOURCE
#include "test_temp.h"
#include "wd_security_identity.h"
#include "wd_security_storage.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void tls_handshake(EVP_PKEY* key, X509* cert, const struct wd_security_pin* pin, int extra_cert, int expect_success) {
    SSL_CTX* server_ctx = SSL_CTX_new(TLS_server_method());
    SSL_CTX* client_ctx = SSL_CTX_new(TLS_client_method());
    WD_TEST_CHECK(server_ctx && client_ctx);
    SSL_CTX* contexts[] = {server_ctx, client_ctx};
    for (size_t i = 0; i < sizeof(contexts) / sizeof(contexts[0]); ++i)
    {
        WD_TEST_CHECK(SSL_CTX_set_min_proto_version(contexts[i], TLS1_3_VERSION) == 1);
        WD_TEST_CHECK(SSL_CTX_set_max_proto_version(contexts[i], TLS1_3_VERSION) == 1);
        WD_TEST_CHECK(SSL_CTX_set1_groups_list(contexts[i], "X25519MLKEM768") == 1);
        WD_TEST_CHECK(SSL_CTX_set1_sigalgs_list(contexts[i], "mldsa65") == 1);
        WD_TEST_CHECK(SSL_CTX_set_ciphersuites(contexts[i], "TLS_AES_256_GCM_SHA384") == 1);
    }
    WD_TEST_CHECK(SSL_CTX_use_certificate(server_ctx, cert) == 1);
    WD_TEST_CHECK(SSL_CTX_use_PrivateKey(server_ctx, key) == 1);
    if (extra_cert)
        WD_TEST_CHECK(SSL_CTX_add1_chain_cert(server_ctx, cert) == 1);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_PEER, NULL);
    /* The callback accepts an immutable pin; use a local copy for the API's
     * void* context, which stays live throughout both SSL objects. */
    struct wd_security_pin context_pin = *pin;
    SSL_CTX_set_cert_verify_callback(client_ctx, wd_security_verify_peer, &context_pin);
    SSL* server     = SSL_new(server_ctx);
    SSL* client     = SSL_new(client_ctx);
    BIO* server_bio = NULL;
    BIO* client_bio = NULL;
    WD_TEST_CHECK(server && client && BIO_new_bio_pair(&server_bio, 0, &client_bio, 0) == 1);
    SSL_set_bio(server, server_bio, server_bio);
    SSL_set_bio(client, client_bio, client_bio);
    SSL_set_accept_state(server);
    SSL_set_connect_state(client);
    int client_done = 0, server_done = 0, failed = 0;
    for (unsigned int i = 0; i < 1000 && !failed && !(client_done && server_done); ++i)
    {
        if (!client_done)
        {
            int rc  = SSL_do_handshake(client);
            int err = SSL_get_error(client, rc);
            if (rc == 1)
                client_done = 1;
            else if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
                failed = 1;
        }
        if (!server_done && !failed)
        {
            int rc  = SSL_do_handshake(server);
            int err = SSL_get_error(server, rc);
            if (rc == 1)
                server_done = 1;
            else if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
                failed = 1;
        }
    }
    if (expect_success)
    {
        if (!client_done || !server_done)
            ERR_print_errors_fp(stderr);
        WD_TEST_CHECK(!failed && client_done && server_done && SSL_get_verify_result(client) == X509_V_OK);
        WD_TEST_CHECK(strcmp(SSL_get_cipher_name(client), "TLS_AES_256_GCM_SHA384") == 0);
    }
    else
    {
        WD_TEST_CHECK(failed && !client_done && SSL_get_verify_result(client) == X509_V_ERR_APPLICATION_VERIFICATION);
    }
    SSL_free(client);
    SSL_free(server);
    SSL_CTX_free(client_ctx);
    SSL_CTX_free(server_ctx);
    ERR_clear_error();
}

static void certificate_tests(EVP_PKEY* key, X509* cert, const struct wd_security_pin* pin) {
    struct wd_security_pin wrong = *pin;
    wrong.bytes[0] ^= 1u;
    WD_TEST_CHECK(wd_security_certificate_verify(cert, pin) == 0);
    WD_TEST_CHECK(wd_security_certificate_verify(cert, &wrong) < 0);
    tls_handshake(key, cert, pin, 0, 1);
    tls_handshake(key, cert, &wrong, 0, 0);
    tls_handshake(key, cert, pin, 1, 0);
    X509* bad = X509_dup(cert);
    WD_TEST_CHECK(bad && X509_gmtime_adj(X509_getm_notAfter(bad), -1) && X509_sign(bad, key, NULL) > 0);
    WD_TEST_CHECK(wd_security_certificate_verify(bad, pin) < 0);
    X509_free(bad);
    bad = X509_dup(cert);
    WD_TEST_CHECK(bad && X509_gmtime_adj(X509_getm_notBefore(bad), 86400) && X509_sign(bad, key, NULL) > 0);
    WD_TEST_CHECK(wd_security_certificate_verify(bad, pin) < 0);
    X509_free(bad);
    /* Remove each required extension and re-sign with the pinned key. */
    int nids[] = {NID_basic_constraints, NID_key_usage, NID_ext_key_usage};
    for (size_t i = 0; i < sizeof(nids) / sizeof(nids[0]); ++i)
    {
        bad = X509_dup(cert);
        WD_TEST_CHECK(bad);
        X509_EXTENSION* ext = X509_delete_ext(bad, X509_get_ext_by_NID(bad, nids[i], -1));
        WD_TEST_CHECK(ext && X509_sign(bad, key, NULL) > 0);
        X509_EXTENSION_free(ext);
        WD_TEST_CHECK(wd_security_certificate_verify(bad, pin) < 0);
        X509_free(bad);
    }
    EVP_PKEY* other = EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65");
    bad             = X509_dup(cert);
    WD_TEST_CHECK(other && bad && X509_sign(bad, other, NULL) > 0);
    WD_TEST_CHECK(wd_security_certificate_verify(bad, pin) < 0);
    EVP_PKEY_free(other);
    X509_free(bad);
    bad                            = X509_dup(cert);
    ASN1_OBJECT*        oid        = OBJ_txt2obj("1.3.6.1.4.1.99999.1", 1);
    ASN1_OCTET_STRING*  value      = ASN1_OCTET_STRING_new();
    const unsigned char null_der[] = {5, 0};
    WD_TEST_CHECK(bad && oid && value && ASN1_OCTET_STRING_set(value, null_der, sizeof(null_der)) == 1);
    X509_EXTENSION* unknown = X509_EXTENSION_create_by_OBJ(NULL, oid, 1, value);
    WD_TEST_CHECK(unknown && X509_add_ext(bad, unknown, -1) == 1 && X509_sign(bad, key, NULL) > 0);
    WD_TEST_CHECK(wd_security_certificate_verify(bad, pin) < 0);
    X509_EXTENSION_free(unknown);
    ASN1_OBJECT_free(oid);
    ASN1_OCTET_STRING_free(value);
    X509_free(bad);
}

int main(void) {
    char temp[PATH_MAX];
    wd_test_security_temp(temp, sizeof(temp), "waydisplay-identity");
    int root = wd_security_storage_open_path(temp, 0);
    WD_TEST_CHECK(root >= 0);
    WD_TEST_CHECK(wd_security_identity_init(root) == 0);
    WD_TEST_CHECK(wd_security_identity_init(root) < 0 && errno == EEXIST);
    EVP_PKEY* key  = NULL;
    X509*     cert = NULL;
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) == 0);
    struct wd_security_pin pin, parsed;
    WD_TEST_CHECK(wd_security_certificate_pin(cert, &pin) == 0);
    char text[WD_SECURITY_PIN_TEXT_BYTES];
    wd_security_pin_format(&pin, text);
    WD_TEST_CHECK(wd_security_pin_parse(text, &parsed) == 0 && CRYPTO_memcmp(pin.bytes, parsed.bytes, sizeof(pin.bytes)) == 0);
    text[sizeof(WD_SECURITY_PIN_PREFIX) - 1u] = 'A';
    WD_TEST_CHECK(wd_security_pin_parse(text, &parsed) < 0);
    WD_TEST_CHECK(wd_security_pin_parse("mldsa65-sha384:1234", &parsed) < 0);
    certificate_tests(key, cert, &pin);
    struct wd_security_pin other = pin;
    other.bytes[1] ^= 1u;
    const char* endpoint = "192.0.2.1:5000";
    WD_TEST_CHECK(wd_security_trust_load(root, endpoint, &parsed) < 0 && errno == ENOENT);
    WD_TEST_CHECK(wd_security_trust_add(root, endpoint, &pin) == 0);
    WD_TEST_CHECK(wd_security_trust_add(root, endpoint, &other) < 0 && errno == EEXIST);
    WD_TEST_CHECK(wd_security_trust_replace(root, endpoint, &other, &pin) < 0 && errno == EACCES);
    WD_TEST_CHECK(wd_security_trust_load(root, endpoint, &parsed) == 0 && CRYPTO_memcmp(pin.bytes, parsed.bytes, sizeof(pin.bytes)) == 0);
    WD_TEST_CHECK(wd_security_trust_replace(root, endpoint, &pin, &other) == 0);
    WD_TEST_CHECK(wd_security_trust_load(root, endpoint, &parsed) == 0 && CRYPTO_memcmp(other.bytes, parsed.bytes, sizeof(pin.bytes)) == 0);
    WD_TEST_CHECK(wd_security_trust_load(root, "192.0.2.1:5001", &parsed) < 0 && errno == ENOENT);
    WD_TEST_CHECK(wd_security_trust_add(root, "[2001:db8::1]:5000", &pin) == 0);
    WD_TEST_CHECK(wd_security_trust_load(root, "[2001:db8::1]:5000", &parsed) == 0 &&
                  !CRYPTO_memcmp(pin.bytes, parsed.bytes, sizeof(pin.bytes)));
    WD_TEST_CHECK(wd_security_trust_remove(root, "[2001:db8::1]:5000") == 0);
    WD_TEST_CHECK(wd_security_trust_load(root, "[2001:db8::1]:5000", &parsed) < 0 && errno == ENOENT);
    WD_TEST_CHECK(wd_security_trust_remove(root, "[2001:db8::1]:5000") < 0 && errno == ENOENT);
    WD_TEST_CHECK(wd_security_trust_load(root, endpoint, &parsed) == 0);

    const char* invalid_endpoints[] = {"[2001:0db8::1]:5000", "::1:5000",     "[127.0.0.1]:5000", "192.0.2.1:05000",  "192.0.2.1:65536",
                                       "192.0.2.1:0",         "192.0.2.1:-1", "../x:5000",        "example.com:5000", "192.000.2.1:5000"};
    for (size_t i = 0; i < sizeof(invalid_endpoints) / sizeof(invalid_endpoints[0]); ++i)
    {
        WD_TEST_CHECK(wd_security_trust_add(root, invalid_endpoints[i], &pin) < 0 && errno == EINVAL);
        WD_TEST_CHECK(wd_security_trust_remove(root, invalid_endpoints[i]) < 0 && errno == EINVAL);
    }
    WD_TEST_CHECK(wd_security_identity_renew(root) == 0);
    EVP_PKEY_free(key);
    X509_free(cert);
    key  = NULL;
    cert = NULL;
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) == 0);
    WD_TEST_CHECK(wd_security_certificate_pin(cert, &parsed) == 0 && CRYPTO_memcmp(pin.bytes, parsed.bytes, sizeof(pin.bytes)) == 0);
    EVP_PKEY_free(key);
    X509_free(cert);
    key          = NULL;
    cert         = NULL;
    int identity = wd_security_storage_open_dir(root, "identity");
    WD_TEST_CHECK(identity >= 0);
    WD_TEST_CHECK(fchmodat(identity, "server-key.pem", 0644, 0) == 0);
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) < 0 && !key && !cert);
    WD_TEST_CHECK(fchmodat(identity, "server-key.pem", 0600, 0) == 0);
    WD_TEST_CHECK(linkat(identity, "server-key.pem", identity, "alias", 0) == 0);
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) < 0 && !key && !cert);
    WD_TEST_CHECK(unlinkat(identity, "alias", 0) == 0);
    WD_TEST_CHECK(renameat(identity, "server-key.pem", identity, "key-backup") == 0);
    WD_TEST_CHECK(symlinkat("key-backup", identity, "server-key.pem") == 0);
    WD_TEST_CHECK(wd_security_identity_load(root, &key, &cert) < 0 && !key && !cert);
    WD_TEST_CHECK(unlinkat(identity, "server-key.pem", 0) == 0 && renameat(identity, "key-backup", identity, "server-key.pem") == 0);
    WD_TEST_CHECK(fchmod(root, 0755) == 0 && wd_security_storage_open_path(temp, 0) < 0);
    WD_TEST_CHECK(fchmod(root, 0700) == 0);
    WD_TEST_CHECK(symlinkat("identity", root, "link") == 0);
    char path[256];
    int  length = snprintf(path, sizeof(path), "%s/link", temp);
    WD_TEST_CHECK(length > 0 && (size_t)length < sizeof(path) && wd_security_storage_open_path(path, 0) < 0);
    WD_TEST_CHECK(unlinkat(root, "link", 0) == 0);
    WD_TEST_CHECK(unlinkat(root, "trust-192.0.2.1-5000.pin", 0) == 0);
    WD_TEST_CHECK(symlinkat("identity/server-cert.pem", root, "trust-192.0.2.1-5000.pin") == 0);
    WD_TEST_CHECK(wd_security_trust_load(root, endpoint, &parsed) < 0);
    WD_TEST_CHECK(wd_security_trust_replace(root, endpoint, &other, &pin) < 0);
    WD_TEST_CHECK(wd_security_trust_remove(root, endpoint) < 0);
    WD_TEST_CHECK(unlinkat(root, "trust-192.0.2.1-5000.pin", 0) == 0);
    WD_TEST_CHECK(unlinkat(identity, "server-key.pem", 0) == 0 && unlinkat(identity, "server-cert.pem", 0) == 0);
    close(identity);
    WD_TEST_CHECK(unlinkat(root, "identity", AT_REMOVEDIR) == 0);
    close(root);
    WD_TEST_CHECK(rmdir(temp) == 0);
    return 0;
}
