#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "wd_security_identity.h"

#include "waydisplay/wd_config.h"
#ifndef _WIN32
#include "wd_security_storage.h"

#include <arpa/inet.h>
#include <dirent.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const char identity_dir[] = "identity";
static const char key_file[]     = "server-key.pem";
static const char cert_file[]    = "server-cert.pem";
#endif
static const char hex[]          = "0123456789abcdef";

static int invalid(void) {
    errno = EINVAL;
    return -1;
}

int wd_security_pin_parse(const char* text, struct wd_security_pin* pin) {
    const size_t prefix = sizeof(WD_SECURITY_PIN_PREFIX) - 1u;
    if (!text || !pin || strlen(text) != WD_SECURITY_PIN_TEXT_BYTES - 1u || memcmp(text, WD_SECURITY_PIN_PREFIX, prefix) != 0)
        return invalid();
    struct wd_security_pin parsed;
    for (size_t i = 0; i < sizeof(parsed.bytes); ++i)
    {
        const char* hi = strchr(hex, text[prefix + 2u * i]);
        const char* lo = strchr(hex, text[prefix + 2u * i + 1u]);
        if (!hi || !lo)
            return invalid();
        parsed.bytes[i] = (unsigned char)(((hi - hex) << 4) | (lo - hex));
    }
    *pin = parsed;
    return 0;
}

void wd_security_pin_format(const struct wd_security_pin* pin, char text[WD_SECURITY_PIN_TEXT_BYTES]) {
    const size_t prefix = sizeof(WD_SECURITY_PIN_PREFIX) - 1u;
    memcpy(text, WD_SECURITY_PIN_PREFIX, prefix);
    for (size_t i = 0; i < sizeof(pin->bytes); ++i)
    {
        text[prefix + 2u * i]      = hex[pin->bytes[i] >> 4];
        text[prefix + 2u * i + 1u] = hex[pin->bytes[i] & 15u];
    }
    text[WD_SECURITY_PIN_TEXT_BYTES - 1u] = '\0';
}

int wd_security_certificate_pin(X509* cert, struct wd_security_pin* pin) {
    if (!cert || !pin)
        return invalid();
    EVP_PKEY* key = X509_get0_pubkey(cert);
    if (!key || !EVP_PKEY_is_a(key, "ML-DSA-65"))
        return invalid();
    unsigned char* der           = NULL;
    int            length        = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &der);
    size_t         digest_length = 0;
    int            ok            = length > 0 && EVP_Q_digest(NULL, "SHA384", NULL, der, (size_t)length, pin->bytes, &digest_length) == 1 &&
                                   digest_length == sizeof(pin->bytes);
    OPENSSL_free(der);
    return ok ? 0 : invalid();
}

/* Verify against a one-leaf private trust store, never the OS CA store.
 * The pin is the trust anchor, not the certificate's subject/hostname. */
static int certificate_policy(X509* cert, const struct wd_security_pin* pin, int check_time) {
    struct wd_security_pin actual;
    if (!cert || !pin || wd_security_certificate_pin(cert, &actual) < 0 ||
        CRYPTO_memcmp(actual.bytes, pin->bytes, sizeof(actual.bytes)) != 0 || X509_get_version(cert) != 2 ||
        X509_get_signature_nid(cert) != NID_ML_DSA_65 || X509_NAME_cmp(X509_get_subject_name(cert), X509_get_issuer_name(cert)) != 0 ||
        X509_verify(cert, X509_get0_pubkey(cert)) != 1)
        return invalid();

    int                critical = -1;
    BASIC_CONSTRAINTS* bc       = X509_get_ext_d2i(cert, NID_basic_constraints, &critical, NULL);
    int                ok       = bc && !bc->ca && !bc->pathlen;
    BASIC_CONSTRAINTS_free(bc);
    ASN1_BIT_STRING* ku = X509_get_ext_d2i(cert, NID_key_usage, &critical, NULL);
    ok                  = ok && ku && ASN1_BIT_STRING_get_bit(ku, 0) && !ASN1_BIT_STRING_get_bit(ku, 5) && !ASN1_BIT_STRING_get_bit(ku, 6);
    ASN1_BIT_STRING_free(ku);
    EXTENDED_KEY_USAGE* eku         = X509_get_ext_d2i(cert, NID_ext_key_usage, &critical, NULL);
    int                 server_auth = 0;
    for (int i = 0; eku && i < sk_ASN1_OBJECT_num(eku); ++i)
    {
        if (OBJ_obj2nid(sk_ASN1_OBJECT_value(eku, i)) == NID_server_auth)
            server_auth = 1;
    }
    EXTENDED_KEY_USAGE_free(eku);
    if (!ok || !server_auth)
        return invalid();
    /* Compare against one instant; ASN1_TIME_compare returns -2 on invalid
     * encodings. Strict verification below rejects unknown critical extensions
     * (IGNORE_CRITICAL is never enabled). */
    if (check_time)
    {
        const time_t current = time(NULL);
        ASN1_TIME*   now     = current == (time_t)-1 ? NULL : ASN1_TIME_set(NULL, current);
        int          before  = now ? ASN1_TIME_compare(X509_get0_notBefore(cert), now) : -2;
        int          after   = now ? ASN1_TIME_compare(X509_get0_notAfter(cert), now) : -2;
        ASN1_TIME_free(now);
        if (before < -1 || before > 0 || after != 1)
            return invalid();
    }
    /* Strict X.509 validation includes extension consistency and leaf purpose.
     * Renewal may validate an expired leaf's key/policy, but it never admits it
     * into a session. NO_CHECK_TIME is confined to that local operation. */
    X509_STORE*     store = X509_STORE_new();
    X509_STORE_CTX* ctx   = X509_STORE_CTX_new();
    unsigned long   flags = X509_V_FLAG_X509_STRICT | X509_V_FLAG_CHECK_SS_SIGNATURE;
    if (!check_time)
        flags |= X509_V_FLAG_NO_CHECK_TIME;
    ok = store && ctx && X509_STORE_add_cert(store, cert) == 1 && X509_STORE_set_flags(store, flags) == 1 &&
         X509_STORE_CTX_init(ctx, store, cert, NULL) == 1 && X509_STORE_CTX_set_purpose(ctx, X509_PURPOSE_SSL_SERVER) == 1 &&
         X509_verify_cert(ctx) == 1;
    X509_STORE_CTX_free(ctx);
    X509_STORE_free(store);
    return ok ? 0 : invalid();
}

int wd_security_certificate_verify(X509* cert, const struct wd_security_pin* pin) {
    return certificate_policy(cert, pin, 1);
}

int wd_security_verify_peer(X509_STORE_CTX* ctx, void* arg) {
    X509* cert            = X509_STORE_CTX_get0_cert(ctx);
    STACK_OF(X509)* chain = X509_STORE_CTX_get0_untrusted(ctx);
    /* In the client-side TLS verifier OpenSSL supplies the received chain,
     * including its leaf. Reject additional certificates, even trusted ones. */
    if (!chain || sk_X509_num(chain) != 1 || !cert || X509_cmp(cert, sk_X509_value(chain, 0)) != 0 ||
        wd_security_certificate_verify(cert, arg) < 0)
    {
        X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }
    X509_STORE_CTX_set_error(ctx, X509_V_OK);
    return 1;
}

#ifndef _WIN32
static int add_extension(X509* cert, int nid, const char* value) {
    X509V3_CTX context;
    X509V3_set_ctx(&context, cert, cert, NULL, NULL, 0);
    X509_EXTENSION* extension = X509V3_EXT_nconf_nid(NULL, &context, nid, value);
    int             ok        = extension && X509_add_ext(cert, extension, -1) == 1;
    X509_EXTENSION_free(extension);
    return ok;
}

static X509* make_certificate(EVP_PKEY* key) {
    X509*      cert    = X509_new();
    BIGNUM*    serial  = BN_new();
    X509_NAME* subject = X509_NAME_new();
    int ok = cert && serial && subject && X509_set_version(cert, 2) == 1 &&
             BN_rand(serial, 128, BN_RAND_TOP_ONE, BN_RAND_BOTTOM_ANY) == 1 && BN_to_ASN1_INTEGER(serial, X509_get_serialNumber(cert)) &&
             X509_gmtime_adj(X509_getm_notBefore(cert), 0) &&
             X509_gmtime_adj(X509_getm_notAfter(cert), (long)WD_SECURITY_IDENTITY_VALIDITY_DAYS * 86400L) &&
             X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, (const unsigned char*)"WayDisplay server", -1, -1, 0) == 1 &&
             X509_set_subject_name(cert, subject) == 1 && X509_set_issuer_name(cert, subject) == 1 && X509_set_pubkey(cert, key) == 1 &&
             add_extension(cert, NID_basic_constraints, "critical,CA:FALSE") &&
             add_extension(cert, NID_key_usage, "critical,digitalSignature") && add_extension(cert, NID_ext_key_usage, "serverAuth") &&
             add_extension(cert, NID_subject_key_identifier, "hash") && add_extension(cert, NID_authority_key_identifier, "keyid:always") &&
             X509_sign(cert, key, NULL) > 0;
    X509_NAME_free(subject);
    BN_free(serial);
    struct wd_security_pin pin;
    if (!ok || wd_security_certificate_pin(cert, &pin) < 0 || wd_security_certificate_verify(cert, &pin) < 0)
    {
        X509_free(cert);
        errno = EINVAL;
        return NULL;
    }
    return cert;
}

static int write_pem(int dir, const char* name, EVP_PKEY* key, X509* cert, int replace) {
    BIO*  bio    = BIO_new(BIO_s_mem());
    char* data   = NULL;
    int   ok     = bio && (key ? PEM_write_bio_PKCS8PrivateKey(bio, key, NULL, NULL, 0, NULL, NULL) : PEM_write_bio_X509(bio, cert)) == 1;
    long  length = bio ? BIO_get_mem_data(bio, &data) : 0;
    int   rc     = -1;
    errno        = EINVAL;
    if (ok && length > 0 && (unsigned long)length <= WD_SECURITY_IDENTITY_MAX_FILE_BYTES)
        rc = wd_security_storage_write(dir, name, data, (size_t)length, replace);
    int error = errno;
    if (key && data && length > 0)
        OPENSSL_cleanse(data, (size_t)length);
    BIO_free(bio);
    errno = error;
    return rc;
}

int wd_security_identity_init(int root) {
    char      temporary[38];
    EVP_PKEY* key     = EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65");
    X509*     cert    = key ? make_certificate(key) : NULL;
    int       rc      = -1;
    int       stage   = -1;
    int       created = 0;
    if (!cert)
    {
        errno = EINVAL;
        goto done;
    }
    if (wd_security_storage_temp_name(temporary, sizeof(temporary)) < 0 || mkdirat(root, temporary, 0700) < 0)
        goto done;
    created = 1;
    stage   = wd_security_storage_open_dir(root, temporary);
    if (stage < 0 || write_pem(stage, key_file, key, NULL, 0) < 0 || write_pem(stage, cert_file, NULL, cert, 0) < 0 ||
        renameat2(root, temporary, root, identity_dir, RENAME_NOREPLACE) < 0)
        goto done;
    created = 0;
    rc      = fsync(root);
done:;
    int error = errno;
    if (stage >= 0)
    {
        if (created)
        {
            unlinkat(stage, key_file, 0);
            unlinkat(stage, cert_file, 0);
        }
        close(stage);
    }
    if (created)
        unlinkat(root, temporary, AT_REMOVEDIR);
    X509_free(cert);
    EVP_PKEY_free(key);
    errno = error;
    return rc;
}

static int no_password(char* buf, int size, int rwflag, void* arg) {
    (void)buf;
    (void)size;
    (void)rwflag;
    (void)arg;
    return -1;
}

static int pem_tail_empty(BIO* bio) {
    char c;
    while (BIO_read(bio, &c, 1) == 1)
    {
        if (c != '\n' && c != '\r' && c != ' ' && c != '\t')
            return 0;
    }
    return 1;
}

static int load_identity(int root, EVP_PKEY** key, X509** cert, int check_time) {
    *key    = NULL;
    *cert   = NULL;
    int dir = wd_security_storage_open_dir(root, identity_dir);
    if (dir < 0)
        return -1;
    unsigned char* data = OPENSSL_malloc(WD_SECURITY_IDENTITY_MAX_FILE_BYTES);
    size_t         len  = 0;
    BIO*           bio  = NULL;
    int            rc   = -1;
    if (!data)
    {
        errno = ENOMEM;
        goto done;
    }
    if (wd_security_storage_read(dir, key_file, data, WD_SECURITY_IDENTITY_MAX_FILE_BYTES, &len) < 0)
        goto done;
    static const char key_start[] = "-----BEGIN PRIVATE KEY-----";
    if (len < sizeof(key_start) - 1u || memcmp(data, key_start, sizeof(key_start) - 1u) != 0)
    {
        errno = EINVAL;
        goto done;
    }
    bio = BIO_new_mem_buf(data, (int)len);
    if (!bio || !(*key = PEM_read_bio_PrivateKey(bio, NULL, no_password, NULL)) || !pem_tail_empty(bio))
    {
        errno = EINVAL;
        goto done;
    }
    EVP_PKEY_CTX* key_ctx = EVP_PKEY_CTX_new_from_pkey(NULL, *key, NULL);
    int           key_ok  = key_ctx && EVP_PKEY_is_a(*key, "ML-DSA-65") && EVP_PKEY_pairwise_check(key_ctx) == 1;
    EVP_PKEY_CTX_free(key_ctx);
    if (!key_ok)
    {
        errno = EINVAL;
        goto done;
    }
    BIO_free(bio);
    bio = NULL;
    OPENSSL_cleanse(data, WD_SECURITY_IDENTITY_MAX_FILE_BYTES);
    if (wd_security_storage_read(dir, cert_file, data, WD_SECURITY_IDENTITY_MAX_FILE_BYTES, &len) < 0)
        goto done;
    static const char cert_start[] = "-----BEGIN CERTIFICATE-----";
    if (len < sizeof(cert_start) - 1u || memcmp(data, cert_start, sizeof(cert_start) - 1u) != 0)
    {
        errno = EINVAL;
        goto done;
    }
    bio = BIO_new_mem_buf(data, (int)len);
    struct wd_security_pin pin;
    if (!bio || !(*cert = PEM_read_bio_X509(bio, NULL, NULL, NULL)) || !pem_tail_empty(bio) || X509_check_private_key(*cert, *key) != 1 ||
        wd_security_certificate_pin(*cert, &pin) < 0 || certificate_policy(*cert, &pin, check_time) < 0)
    {
        errno = EINVAL;
        goto done;
    }
    rc = 0;
done:;
    int error = errno;
    BIO_free(bio);
    OPENSSL_clear_free(data, WD_SECURITY_IDENTITY_MAX_FILE_BYTES);
    close(dir);
    if (rc < 0)
    {
        EVP_PKEY_free(*key);
        X509_free(*cert);
        *key  = NULL;
        *cert = NULL;
    }
    errno = error;
    return rc;
}

int wd_security_identity_load(int root, EVP_PKEY** key, X509** cert) {
    if (!key || !cert)
        return invalid();
    return load_identity(root, key, cert, 1);
}

int wd_security_identity_renew(int root) {
    EVP_PKEY* key = NULL;
    X509*     old = NULL;
    if (load_identity(root, &key, &old, 0) < 0)
        return -1;
    X509* cert  = make_certificate(key);
    int   dir   = cert ? wd_security_storage_open_dir(root, identity_dir) : -1;
    int   rc    = dir < 0 ? -1 : write_pem(dir, cert_file, NULL, cert, 1);
    int   error = errno;
    if (dir >= 0)
        close(dir);
    X509_free(cert);
    X509_free(old);
    EVP_PKEY_free(key);
    errno = error;
    return rc;
}

/* A separate canonical filename for each IPv4:port or [IPv6]:port. No hostnames, aliases,
 * path separators or alternate decimal forms can select the same endpoint. */
static int trust_name(const char* endpoint, char name[64]) {
    if (!endpoint)
        return invalid();
    const char* colon = strrchr(endpoint, ':');
    if (!colon || colon == endpoint)
        return invalid();
    const bool v6 = endpoint[0] == '[';
    if (v6 && (colon - endpoint < 4 || colon[-1] != ']'))
        return invalid();
    size_t length = (size_t)(colon - endpoint) - (v6 ? 2u : 0u);
    if (length >= INET6_ADDRSTRLEN)
        return invalid();
    char ip[INET6_ADDRSTRLEN], canonical[INET6_ADDRSTRLEN];
    memcpy(ip, endpoint + (v6 ? 1 : 0), length);
    ip[length]                 = 0;
    struct wd_endpoint address = {0};
    if (!wd_endpoint_parse(&address, ip) || (address.sin_family == AF_INET6) != v6 ||
        !wd_endpoint_ip(&address, canonical, sizeof(canonical)) || strcmp(ip, canonical) != 0)
        return invalid();
    const char* p = colon + 1;
    if (*p < '1' || *p > '9')
        return invalid();
    unsigned int port = 0;
    for (; *p; ++p)
    {
        if (*p < '0' || *p > '9' || port > 6553u)
            return invalid();
        port = port * 10u + (unsigned int)(*p - '0');
    }
    if (port > 65535u)
        return invalid();
    int n = snprintf(name, 64, "trust-%s-%u.pin", canonical, port);
    return n > 0 && n < 64 ? 0 : invalid();
}

int wd_security_trust_load(int root, const char* endpoint, struct wd_security_pin* pin) {
    char          name[64];
    unsigned char data[WD_SECURITY_PIN_TEXT_BYTES];
    size_t        len;
    if (!pin || trust_name(endpoint, name) < 0)
        return invalid();
    if (wd_security_storage_read(root, name, data, sizeof(data), &len) < 0)
        return -1;
    if (len != sizeof(data) || data[len - 1u] != '\n' || memchr(data, '\0', len))
        return invalid();
    data[len - 1u] = '\0';
    return wd_security_pin_parse((const char*)data, pin);
}

/* Invert trust_name only for canonical store entries. Never print directory
 * contents directly or treat a filename alone as proof of a valid pin. */
static int trust_endpoint(const char* name, char endpoint[64]) {
    size_t size = strlen(name);
    if (size < 13 || size >= 64 || strncmp(name, "trust-", 6) || strcmp(name + size - 4, ".pin"))
        return 0;
    char address[64], canonical[64];
    memcpy(address, name + 6, size - 10);
    address[size - 10] = '\0';
    char* port = strrchr(address, '-');
    if (!port)
        return 0;
    *port++ = '\0';
    int n = snprintf(endpoint, 64, strchr(address, ':') ? "[%s]:%s" : "%s:%s", address, port);
    return n > 0 && n < 64 && trust_name(endpoint, canonical) == 0 && strcmp(name, canonical) == 0;
}

int wd_security_trust_list(int root, FILE* output) {
    struct dirent** entries = NULL;
    int count = scandirat(root, ".", &entries, NULL, alphasort);
    if (count < 0)
        return -1;
    int error = 0;
    for (int i = 0; i < count; ++i)
    {
        char endpoint[64];
        struct wd_security_pin pin;
        if (trust_endpoint(entries[i]->d_name, endpoint))
        {
            if (wd_security_trust_load(root, endpoint, &pin) < 0)
            {
                /* Another process may have removed this entry since the scan. */
                if (errno != ENOENT && !error)
                    error = errno;
            }
            else if (fprintf(output, "%s\n", endpoint) < 0 && !error)
                error = errno;
        }
        free(entries[i]);
    }
    free(entries);
    if (fflush(output) < 0 && !error)
        error = errno;
    if (error)
    {
        errno = error;
        return -1;
    }
    return 0;
}

static int trust_write(int root, const char* endpoint, const struct wd_security_pin* pin, int replace) {
    char name[64];
    char text[WD_SECURITY_PIN_TEXT_BYTES];
    if (!pin || trust_name(endpoint, name) < 0)
        return invalid();
    wd_security_pin_format(pin, text);
    text[sizeof(text) - 1u] = '\n';
    return wd_security_storage_write(root, name, text, sizeof(text), replace);
}

int wd_security_trust_add(int root, const char* endpoint, const struct wd_security_pin* pin) {
    return trust_write(root, endpoint, pin, 0);
}

static int trust_update(int root, const char* endpoint, const struct wd_security_pin* old_pin,
                        const struct wd_security_pin* new_pin) {
    char name[64];
    if (trust_name(endpoint, name) < 0)
        return -1;
    /* Separate open description: do not change lock state of caller's fd. */
    int lock = openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock < 0)
        return -1;
    int rc = -1;
    if (flock(lock, LOCK_EX) == 0)
    {
        struct wd_security_pin actual;
        if (wd_security_trust_load(root, endpoint, &actual) == 0)
        {
            if (!new_pin)
                rc = unlinkat(root, name, 0) < 0 ? -1 : fsync(root);
            else if (CRYPTO_memcmp(actual.bytes, old_pin->bytes, sizeof(actual.bytes)) == 0)
                rc = trust_write(root, endpoint, new_pin, 1);
            else
                errno = EACCES;
        }
    }
    int error = errno;
    close(lock);
    errno = error;
    return rc;
}

int wd_security_trust_remove(int root, const char* endpoint) {
    return trust_update(root, endpoint, NULL, NULL);
}

int wd_security_trust_replace(int root, const char* endpoint, const struct wd_security_pin* old_pin,
                              const struct wd_security_pin* new_pin) {
    if (!old_pin || !new_pin)
        return invalid();
    return trust_update(root, endpoint, old_pin, new_pin);
}
#endif
