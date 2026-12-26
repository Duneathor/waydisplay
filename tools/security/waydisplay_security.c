#include "waydisplay/wd_security.h"
#include "wd_security_identity.h"
#include "wd_security_credentials.h"
#include "wd_security_tls.h"
#include "wd_password_input.h"
#include <openssl/crypto.h>
#include "wd_security_storage.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void usage(FILE* output) {
    fputs("Usage: waydisplay-security init | fingerprint | renew\n"
          "       waydisplay-security set-password\n"
          "       waydisplay-security check-server | check-client IP:PORT\n"
          "       waydisplay-security trust IP:PORT FINGERPRINT\n"
          "       waydisplay-security trust-list\n"
          "       waydisplay-security trust-remove IP:PORT\n"
          "       waydisplay-security trust-show IP:PORT\n"
          "       waydisplay-security trust-replace IP:PORT OLD_PIN NEW_PIN\n"
          "Set passwords in a terminal. Input is hidden and must be confirmed.\n"
          "Use [IPv6]:PORT for IPv6.\n"
          "Obtain fingerprints through an independent trusted channel.\n"
          "Checks validate local provisioning. Use --security full on both peers to authenticate.\n",
          output);
}

/* Reuse the production component constructors without opening sockets or
 * starting authentication workers. Never create or repair credential files
 * during a check. The loaded verifier and private key are retired on return. */
static int check_server(int root) {
    EVP_PKEY* key = NULL;
    X509* cert = NULL;
    struct wd_security_credential credential = {0};
    struct wd_security_tls_server* tls = NULL;
    int rc = wd_security_identity_load(root, &key, &cert);
    if (rc == 0) rc = wd_security_credential_load(root, &credential);
    if (rc == 0 && wd_security_tls_server_create(&tls, key, cert) != 0) {
        errno = EIO;
        rc = -1;
    }
    int error = errno;
    wd_security_tls_server_destroy(tls);
    wd_security_credential_clear(&credential);
    EVP_PKEY_free(key);
    X509_free(cert);
    errno = error;
    return rc;
}

static int check_client(int root, const char* endpoint) {
    struct wd_security_pin pin;
    struct wd_security_tls* tls = NULL;
    int rc = wd_security_trust_load(root, endpoint, &pin);
    if (rc == 0 && wd_security_tls_connect(&tls, WD_SECURITY_CHANNEL_CONTROL, &pin, 0) != 0) {
        errno = EIO;
        rc = -1;
    }
    int error = errno;
    wd_security_tls_destroy(tls);
    errno = error;
    return rc;
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--help") == 0) { usage(stdout); return 0; }
    if (argc < 2) { usage(stderr); return 2; }
    const char* cmd = argv[1];
    int init = argc == 2 && strcmp(cmd, "init") == 0;
    int fingerprint = argc == 2 && strcmp(cmd, "fingerprint") == 0;
    int renew = argc == 2 && strcmp(cmd, "renew") == 0;
    int trust = argc == 4 && strcmp(cmd, "trust") == 0;
    int check_server_config = argc == 2 && strcmp(cmd, "check-server") == 0;
    int check_client_config = argc == 3 && strcmp(cmd, "check-client") == 0;
    int show = argc == 3 && strcmp(cmd, "trust-show") == 0;
    int list = argc == 2 && strcmp(cmd, "trust-list") == 0;
    int remove_pin = argc == 3 && strcmp(cmd, "trust-remove") == 0;
    int set_password = argc == 2 && strcmp(cmd, "set-password") == 0;
    int replace = argc == 5 && strcmp(cmd, "trust-replace") == 0;
    if (!(init || fingerprint || renew || trust || show || list || remove_pin || replace ||
          set_password || check_server_config || check_client_config)) {
        usage(stderr);
        return 2;
    }
    struct wd_security_pin pin, next;
    if (((trust || replace) && wd_security_pin_parse(argv[3], &pin) < 0) ||
        (replace && wd_security_pin_parse(argv[4], &next) < 0)) {
        fputs("Invalid fingerprint format. Use the complete value printed by waydisplay-security fingerprint.\n", stderr);
        return 2;
    }
    struct wd_security_backend* backend = NULL;
    enum wd_security_backend_result result = wd_security_backend_create(&backend);
    if (result != WD_SECURITY_BACKEND_OK) {
        fprintf(stderr, "%s\n", wd_security_backend_result_string(result)); return 1;
    }
    int root = wd_security_storage_open(init || trust || set_password);
    int rc = (list && root < 0 && errno == ENOENT) ? 0 : -1;
    if (root >= 0) {
        if (set_password) {
            unsigned char password[WD_SECURITY_PASSWORD_MAX_BYTES + 1u];
            size_t length = 0;
            if (wd_password_input(password, &length) == 0)
                rc = wd_security_credential_set(backend, root, password, length);
            OPENSSL_cleanse(password, sizeof(password));
        } else if (check_server_config) rc = check_server(root);
        else if (check_client_config) rc = check_client(root, argv[2]);
        else if (init) rc = wd_security_identity_init(root);
        else if (renew) rc = wd_security_identity_renew(root);
        else if (list) rc = wd_security_trust_list(root, stdout);
        else if (remove_pin) rc = wd_security_trust_remove(root, argv[2]);
        else if (trust) rc = wd_security_trust_add(root, argv[2], &pin);
        else if (replace) rc = wd_security_trust_replace(root, argv[2], &pin, &next);
        else if (show) rc = wd_security_trust_load(root, argv[2], &pin);
        else {
            EVP_PKEY* key = NULL;
            X509* cert = NULL;
            rc = wd_security_identity_load(root, &key, &cert);
            if (rc == 0) rc = wd_security_certificate_pin(cert, &pin);
            EVP_PKEY_free(key); X509_free(cert);
        }
        if (rc == 0 && (fingerprint || show)) {
            char text[WD_SECURITY_PIN_TEXT_BYTES];
            wd_security_pin_format(&pin, text);
            puts(text);
        }
    }
    int error = errno;
    if (root >= 0) close(root);
    wd_security_backend_destroy(backend);
    if (rc == 0 && remove_pin) printf("Removed trust for %s\n", argv[2]);
    if (rc == 0 && set_password) puts("Password verifier installed");
    if (rc == 0 && (check_server_config || check_client_config))
        puts("Local provisioning valid. Checks do not start a session.");
    if (rc < 0) {
        if (remove_pin && error == ENOENT)
            fputs("No trusted fingerprint for this endpoint.\n", stderr);
        else if (init && error == EEXIST)
            fputs("Server identity files already exist. Use fingerprint to check the existing identity.\n", stderr);
        else
            fprintf(stderr, "Security %s failed: %s\n", cmd, strerror(error));
    }
    return rc == 0 ? 0 : 1;
}
