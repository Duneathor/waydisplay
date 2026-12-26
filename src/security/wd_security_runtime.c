#include "waydisplay/wd_endpoint.h"
#include "wd_security_runtime.h"

#include "wd_security_storage.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct wd_security_runtime {
    struct wd_security_backend*    backend;
    struct wd_security_tls_server* profile;
    struct wd_security_auth_pool*  pool;
    struct wd_security_pin         pin;
    int                            client;
    char                           endpoint[INET6_ADDRSTRLEN + 9];
};

void wd_security_runtime_destroy(struct wd_security_runtime* r) {
    if (!r)
        return;
    wd_security_auth_pool_destroy(r->pool);
    wd_security_tls_server_destroy(r->profile);
    wd_security_backend_destroy(r->backend);
    free(r);
}

static int initialize(struct wd_security_runtime** out) {
    *out = calloc(1, sizeof(**out));
    if (!*out)
        return -ENOMEM;
    enum wd_security_backend_result result = wd_security_backend_create(&(*out)->backend);
    if (result != WD_SECURITY_BACKEND_OK)
    {
        wd_security_runtime_destroy(*out);
        *out = NULL;
        return result == WD_SECURITY_BACKEND_ALLOCATION_FAILED ? -ENOMEM : -ENOTSUP;
    }
    return 0;
}

int wd_security_runtime_server_load(struct wd_security_runtime** out, int root) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (root < 0)
        return -EBADF;
    struct wd_security_runtime* r  = NULL;
    int                         rc = initialize(&r);
    if (rc < 0)
        return rc;
    EVP_PKEY*                     key        = NULL;
    X509*                         cert       = NULL;
    struct wd_security_credential credential = {0};
    if (wd_security_identity_load(root, &key, &cert) < 0)
        rc = -errno;
    if (!rc && wd_security_credential_load(root, &credential) < 0)
        rc = -errno;
    if (!rc)
        rc = wd_security_tls_server_create(&r->profile, key, cert);
    if (!rc)
        rc = wd_security_auth_pool_create(&r->pool, r->backend, &credential);
    wd_security_credential_clear(&credential);
    EVP_PKEY_free(key);
    X509_free(cert);
    if (rc < 0)
    {
        wd_security_runtime_destroy(r);
        return rc;
    }
    *out = r;
    return 0;
}

int wd_security_runtime_client_load(struct wd_security_runtime** out, int root, const char* endpoint) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (root < 0)
        return -EBADF;
    if (!endpoint)
        return -EINVAL;
    struct wd_security_runtime* r  = NULL;
    int                         rc = initialize(&r);
    if (rc < 0)
        return rc;
    r->client = 1;
    if (wd_security_trust_load(root, endpoint, &r->pin) < 0)
        rc = -errno;
    if (!rc)
        memcpy(r->endpoint, endpoint, strlen(endpoint) + 1);
    /* Validate local control profile without creating a connection. */
    struct wd_security_tls* tls = NULL;
    if (!rc)
        rc = wd_security_tls_connect(&tls, WD_SECURITY_CHANNEL_CONTROL, &r->pin, 0);
    wd_security_tls_destroy(tls);
    if (rc < 0)
    {
        wd_security_runtime_destroy(r);
        return rc;
    }
    *out = r;
    return 0;
}

int wd_security_runtime_server_create(struct wd_security_runtime** out) {
    if (!out)
        return -EINVAL;
    *out     = NULL;
    int root = wd_security_storage_open(0);
    if (root < 0)
        return -errno;
    int rc = wd_security_runtime_server_load(out, root);
    close(root);
    return rc;
}

int wd_security_runtime_client_create(struct wd_security_runtime** out, const char* endpoint) {
    if (!out)
        return -EINVAL;
    *out     = NULL;
    int root = wd_security_storage_open(0);
    if (root < 0)
        return -errno;
    int rc = wd_security_runtime_client_load(out, root, endpoint);
    close(root);
    return rc;
}

const struct wd_security_backend* wd_security_runtime_backend(const struct wd_security_runtime* r) {
    return r ? r->backend : NULL;
}
const struct wd_security_tls_server* wd_security_runtime_server_profile(const struct wd_security_runtime* r) {
    return r ? r->profile : NULL;
}
struct wd_security_auth_pool* wd_security_runtime_auth_pool(const struct wd_security_runtime* r) {
    return r ? r->pool : NULL;
}
const struct wd_security_pin* wd_security_runtime_client_pin(const struct wd_security_runtime* r) {
    return r && r->client ? &r->pin : NULL;
}

int wd_security_runtime_client_matches(const struct wd_security_runtime* r, const struct wd_endpoint* peer) {
    if (!r || !r->client || !peer || !wd_endpoint_len(peer) || !peer->sin_port)
        return 0;
    char ip[INET6_ADDRSTRLEN], endpoint[INET6_ADDRSTRLEN + 9];
    if (!wd_endpoint_ip(peer, ip, sizeof(ip)))
        return 0;
    int n = snprintf(endpoint, sizeof(endpoint), peer->sin_family == AF_INET6 ? "[%s]:%u" : "%s:%u", ip, (unsigned)ntohs(peer->sin_port));
    return n > 0 && (size_t)n < sizeof(endpoint) && !strcmp(endpoint, r->endpoint);
}
