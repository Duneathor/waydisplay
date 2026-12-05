#define _POSIX_C_SOURCE 200809L
#include "wd_security_tls.h"

#include "waydisplay/wd_config.h"

#include <errno.h>
#include <limits.h>
#include <openssl/err.h>
#include <openssl/ssl3.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_tls_server {
    SSL_CTX* context;
};

struct wd_security_tls {
    SSL*                           ssl;
    BIO*                           network;
    struct wd_security_pin         pin;
    enum wd_security_channel_class channel;
    uint64_t                       deadline;
    size_t                         pending_write;
    struct wd_security_tls_usage   usage;
    struct wd_security_tls_metrics metrics;
    uint64_t                       started_ms;
    uint64_t                       rekey_deadline;
    int                            rekey_force, rekey_running, rekey_wait_peer;
    enum wd_security_tls_retry     retry;
    int                            server;
    int                            established;
    int                            auth_claimed;
    int                            root_exported;
    int                            bind_claimed;
    int                            failed;
    int                            input_eof;
    int                            closing;
    int                            closed;
};

/* OpenSSL's message callback reports the outer record header once per
 * actual record, not once per SSL_write. KeyUpdate handshake callbacks
 * occur after that record header, and inbound messages are authenticated.
 * Initial handshake records are not charged to the application traffic key. */
static void record_message(int write_p, int version, int type, const void* buf, size_t len, SSL* ssl, void* arg) {
    (void)version;
    (void)arg;
    struct wd_security_tls* tls = SSL_get_app_data(ssl);
    if (!tls || !tls->established)
        return;
    const unsigned char* bytes = buf;
    uint64_t*            count = write_p ? &tls->usage.sent : &tls->usage.received;
    if (type == SSL3_RT_HEADER && len == SSL3_RT_HEADER_LENGTH && bytes[0] == SSL3_RT_APPLICATION_DATA)
    {
        uint64_t* total = write_p ? &tls->metrics.sent_records : &tls->metrics.received_record_headers;
        *total          = wd_security_metric_add(*total, 1);
        if (++*count > WD_SECURITY_TLS_REKEY_HARD_RECORDS)
            tls->failed = -EKEYEXPIRED;
    }
    else if (type == SSL3_RT_HANDSHAKE && len == 5 && bytes[0] == SSL3_MT_KEY_UPDATE)
    {
        *count = 0;
        if (write_p)
            ++tls->usage.send_updates;
        else
        {
            ++tls->usage.receive_updates;
            tls->rekey_wait_peer = 0;
            if (!tls->rekey_running)
                tls->rekey_deadline = 0;
        }
    }
}
static const char* channel_alpn(enum wd_security_channel_class channel) {
    switch (channel)
    {
    case WD_SECURITY_CHANNEL_CONTROL:
        return WD_SECURITY_ALPN_CONTROL;
    case WD_SECURITY_CHANNEL_INPUT:
        return WD_SECURITY_ALPN_INPUT;
    case WD_SECURITY_CHANNEL_SELECTION:
        return WD_SECURITY_ALPN_SELECTION;
    case WD_SECURITY_CHANNEL_VIDEO:
        return WD_SECURITY_ALPN_VIDEO;
    case WD_SECURITY_CHANNEL_AUDIO:
        return WD_SECURITY_ALPN_AUDIO;
    default:
        return NULL;
    }
}

static const char* channel_suite(enum wd_security_channel_class channel) {
    if (!channel_alpn(channel))
        return NULL;
    return channel == WD_SECURITY_CHANNEL_VIDEO || channel == WD_SECURITY_CHANNEL_AUDIO ? "TLS_CHACHA20_POLY1305_SHA256"
                                                                                        : "TLS_AES_256_GCM_SHA384";
}

/* ALPN list excludes its two-byte extension length. Require one exact name;
 * neither a list of preferences nor an unknown class is valid in WDSEC1. */
static enum wd_security_channel_class parse_alpn(const unsigned char* data, size_t size) {
    if (!data || size < 2 || (size_t)data[0] != size - 1)
        return 0;
    for (int i = WD_SECURITY_CHANNEL_CONTROL; i <= WD_SECURITY_CHANNEL_AUDIO; ++i)
    {
        const enum wd_security_channel_class channel = (enum wd_security_channel_class)i;
        const char*                          name    = channel_alpn(channel);
        if (strlen(name) == size - 1 && memcmp(data + 1, name, size - 1) == 0)
            return channel;
    }
    return 0;
}

static int client_hello(SSL* ssl, int* alert, void* arg) {
    (void)arg;
    struct wd_security_tls* tls  = SSL_get_app_data(ssl);
    const unsigned char*    data = NULL;
    size_t                  size = 0;
    /* No resumption or early data in this profile. Reject the extensions,
     * rather than merely ignoring them and continuing as a full handshake. */
    if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_psk, &data, &size) ||
        SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_early_data, &data, &size))
    {
        *alert = SSL_AD_ILLEGAL_PARAMETER;
        return SSL_CLIENT_HELLO_ERROR;
    }
    if (!tls || !SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, &data, &size) || size < 4 ||
        (((size_t)data[0] << 8) | data[1]) != size - 2)
    {
        *alert = SSL_AD_NO_APPLICATION_PROTOCOL;
        return SSL_CLIENT_HELLO_ERROR;
    }
    const enum wd_security_channel_class channel = parse_alpn(data + 2, size - 2);
    if (!channel || (tls->channel && tls->channel != channel))
    {
        *alert = SSL_AD_NO_APPLICATION_PROTOCOL;
        return SSL_CLIENT_HELLO_ERROR;
    }
    /* ClientHello callback runs before cipher selection. Configure THIS SSL,
     * never mutate the shared listener context (including on HRR). */
    if (SSL_set_ciphersuites(ssl, channel_suite(channel)) != 1)
    {
        *alert = SSL_AD_INTERNAL_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
    }
    tls->channel = channel;
    return SSL_CLIENT_HELLO_SUCCESS;
}

static int select_alpn(SSL* ssl, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void* arg) {
    (void)arg;
    const struct wd_security_tls* tls = SSL_get_app_data(ssl);
    if (!tls || !tls->channel || parse_alpn(in, inlen) != tls->channel)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out    = in + 1;
    *outlen = in[0];
    return SSL_TLSEXT_ERR_OK;
}

static int verify_pin(X509_STORE_CTX* ctx, void* arg) {
    (void)arg;
    SSL*                    ssl = X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx());
    struct wd_security_tls* tls = ssl ? SSL_get_app_data(ssl) : NULL;
    if (!tls || tls->server)
    {
        X509_STORE_CTX_set_error(ctx, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    }
    return wd_security_verify_peer(ctx, &tls->pin);
}

static SSL_CTX* make_context(int server) {
    SSL_CTX* ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!ctx)
        return NULL;
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 || SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set1_groups_list(ctx, "X25519MLKEM768") != 1 || SSL_CTX_set1_sigalgs_list(ctx, "mldsa65") != 1 ||
        SSL_CTX_set_ciphersuites(ctx, "TLS_AES_256_GCM_SHA384") != 1 || SSL_CTX_set_max_early_data(ctx, 0) != 1 ||
        SSL_CTX_set_recv_max_early_data(ctx, 0) != 1 || SSL_CTX_set_num_tickets(ctx, 0) != 1)
    {
        SSL_CTX_free(ctx);
        return NULL;
    }
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_clear_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF | SSL_OP_ALLOW_NO_DHE_KEX);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_read_ahead(ctx, 0);
    SSL_CTX_set_max_cert_list(ctx, WD_SECURITY_IDENTITY_MAX_FILE_BYTES);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_AUTO_RETRY);
    if (server)
    {
        SSL_CTX_set_client_hello_cb(ctx, client_hello, NULL);
        SSL_CTX_set_alpn_select_cb(ctx, select_alpn, NULL);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL); /* password later, no client certificate */
    }
    else
    {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        SSL_CTX_set_cert_verify_callback(ctx, verify_pin, NULL);
    }
    return ctx;
}

int wd_security_tls_server_create(struct wd_security_tls_server** out, EVP_PKEY* key, X509* cert) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!key || !cert)
        return -EINVAL;
    struct wd_security_pin pin;
    if (wd_security_certificate_pin(cert, &pin) < 0 || wd_security_certificate_verify(cert, &pin) < 0)
        return -EACCES;
    struct wd_security_tls_server* server = calloc(1, sizeof(*server));
    if (!server)
        return -ENOMEM;
    server->context = make_context(1);
    if (!server->context || SSL_CTX_use_certificate(server->context, cert) != 1 || SSL_CTX_use_PrivateKey(server->context, key) != 1 ||
        SSL_CTX_check_private_key(server->context) != 1)
    {
        wd_security_tls_server_destroy(server);
        return -EPROTO;
    }
    *out = server;
    return 0;
}

void wd_security_tls_server_destroy(struct wd_security_tls_server* server) {
    if (!server)
        return;
    SSL_CTX_free(server->context);
    free(server);
}

void wd_security_tls_destroy(struct wd_security_tls* tls) {
    if (!tls)
        return;
    SSL_free(tls->ssl);
    BIO_free(tls->network);
    OPENSSL_cleanse(tls, sizeof(*tls));
    free(tls);
}

static int make_connection(struct wd_security_tls** out, SSL_CTX* ctx, int server, enum wd_security_channel_class channel,
                           const struct wd_security_pin* pin, uint64_t now_ms) {
    struct wd_security_tls* tls = calloc(1, sizeof(*tls));
    if (!tls)
        return -ENOMEM;
    tls->server     = server;
    tls->started_ms = now_ms;
    tls->channel    = channel;
    if (pin)
        tls->pin = *pin;
    tls->deadline = now_ms > UINT64_MAX - WD_SECURITY_HANDSHAKE_TIMEOUT_MS ? UINT64_MAX : now_ms + WD_SECURITY_HANDSHAKE_TIMEOUT_MS;
    tls->ssl      = SSL_new(ctx);
    BIO* internal = NULL;
    if (!tls->ssl || SSL_set_app_data(tls->ssl, tls) != 1 ||
        BIO_new_bio_pair(&internal, WD_SECURITY_TLS_PENDING_BYTES / 2u, &tls->network, WD_SECURITY_TLS_PENDING_BYTES / 2u) != 1)
    {
        BIO_free(internal);
        wd_security_tls_destroy(tls);
        return -ENOMEM;
    }
    SSL_set_bio(tls->ssl, internal, internal);
    SSL_set_msg_callback(tls->ssl, record_message);
    if (server)
    {
        SSL_set_accept_state(tls->ssl);
    }
    else
    {
        const char*   name = channel_alpn(channel);
        unsigned char alpn[256];
        const size_t  size = strlen(name);
        alpn[0]            = (unsigned char)size;
        memcpy(alpn + 1, name, size);
        if (SSL_set_alpn_protos(tls->ssl, alpn, (unsigned int)size + 1u) != 0 ||
            SSL_set_ciphersuites(tls->ssl, channel_suite(channel)) != 1)
        {
            wd_security_tls_destroy(tls);
            return -EPROTO;
        }
        SSL_set_connect_state(tls->ssl);
    }
    *out = tls;
    return 0;
}

int wd_security_tls_accept(struct wd_security_tls** out, const struct wd_security_tls_server* server, uint64_t now_ms) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!server)
        return -EINVAL;
    return make_connection(out, server->context, 1, 0, NULL, now_ms);
}

int wd_security_tls_connect(struct wd_security_tls** out, enum wd_security_channel_class channel, const struct wd_security_pin* pin,
                            uint64_t now_ms) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!pin || !channel_alpn(channel))
        return -EINVAL;
    SSL_CTX* ctx = make_context(0);
    if (!ctx)
        return -EPROTO;
    int rc = make_connection(out, ctx, 0, channel, pin, now_ms);
    SSL_CTX_free(ctx);
    return rc;
}

static int fail(struct wd_security_tls* tls, int error) {
    tls->failed = error;
    return error;
}

/* SSL_get_error must be called immediately by the same owner, with the
 * calling thread's error queue cleared before the SSL operation. */
static int ssl_result(struct wd_security_tls* tls, int rc, int* want_write) {
    const int error = SSL_get_error(tls->ssl, rc);
    if (want_write)
        *want_write = error == SSL_ERROR_WANT_WRITE;
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
        return -EAGAIN;
    if (error == SSL_ERROR_ZERO_RETURN)
        return 0;
    return fail(tls, -EPROTO);
}

static int verify_profile(struct wd_security_tls* tls) {
    const unsigned char* alpn      = NULL;
    unsigned int         alpn_size = 0;
    SSL_get0_alpn_selected(tls->ssl, &alpn, &alpn_size);
    const char* expected  = channel_alpn(tls->channel);
    const char* group     = SSL_group_to_name(tls->ssl, SSL_get_negotiated_group(tls->ssl));
    const char* signature = NULL;
    const int   signature_ok =
        tls->server ? SSL_get0_signature_name(tls->ssl, &signature) : SSL_get0_peer_signature_name(tls->ssl, &signature);
    return expected && alpn && alpn_size == strlen(expected) && memcmp(alpn, expected, alpn_size) == 0 &&
           SSL_version(tls->ssl) == TLS1_3_VERSION && group && strcmp(group, "X25519MLKEM768") == 0 && signature_ok == 1 && signature &&
           strcmp(signature, "mldsa65") == 0 && strcmp(SSL_get_cipher_name(tls->ssl), channel_suite(tls->channel)) == 0 &&
           !SSL_session_reused(tls->ssl) && SSL_get_early_data_status(tls->ssl) == SSL_EARLY_DATA_NOT_SENT &&
           !SSL_get_current_compression(tls->ssl) && (tls->server || SSL_get_verify_result(tls->ssl) == X509_V_OK);
}

int wd_security_tls_handshake(struct wd_security_tls* tls, uint64_t now_ms) {
    if (!tls)
        return -EINVAL;
    if (tls->failed)
        return tls->failed;
    if (tls->established)
        return 1;
    if (now_ms >= tls->deadline)
        return fail(tls, -ETIMEDOUT);
    ERR_clear_error();
    const int rc = SSL_do_handshake(tls->ssl);
    if (rc != 1)
    {
        const int result = ssl_result(tls, rc, NULL);
        return result == 0 ? fail(tls, -EPROTO) : result;
    }
    if (!verify_profile(tls))
        return fail(tls, -EPROTO);
    tls->established              = 1;
    tls->metrics.verified_channel = (unsigned int)tls->channel;
    tls->metrics.handshake_ms     = now_ms >= tls->started_ms ? now_ms - tls->started_ms : 0;
    return 1;
}

uint64_t wd_security_tls_deadline(const struct wd_security_tls* tls) {
    return tls ? tls->deadline : 0;
}

enum wd_security_channel_class wd_security_tls_channel(const struct wd_security_tls* tls) {
    return tls && tls->established && !tls->failed && !tls->closing && !tls->closed && !tls->input_eof ? tls->channel : 0;
}

int wd_security_tls_claim_auth(struct wd_security_tls* tls, int server) {
    if (wd_security_tls_channel(tls) != WD_SECURITY_CHANNEL_CONTROL || tls->server != !!server || tls->auth_claimed || tls->closing ||
        tls->closed || tls->retry != WD_SECURITY_TLS_RETRY_NONE)
        return -EINVAL;
    tls->auth_claimed = 1;
    return 0;
}

static int exporter_ready(const struct wd_security_tls* tls) {
    return wd_security_tls_channel(tls) && !tls->closing && !tls->closed && !tls->input_eof && tls->retry == WD_SECURITY_TLS_RETRY_NONE;
}
static int export_context(struct wd_security_tls* tls, const char* label, const void* context, size_t length,
                          unsigned char out[WD_SECURITY_SHA384_BYTES]) {
    unsigned char bytes[2u + sizeof(struct wd_security_bind_ok_wire)];
    bytes[0] = (unsigned char)WD_SECURITY_PROTOCOL_VERSION;
    bytes[1] = (unsigned char)(WD_SECURITY_PROTOCOL_VERSION >> 8);
    memcpy(bytes + 2u, context, length);
    return SSL_export_keying_material(tls->ssl, out, WD_SECURITY_SHA384_BYTES, label, strlen(label), bytes, 2u + length, 1) == 1 ? 0 : -EIO;
}
int wd_security_tls_export_root(struct wd_security_tls* tls, const unsigned char sid[WD_SECURITY_SID_BYTES],
                                unsigned char root[WD_SECURITY_SHA384_BYTES]) {
    if (!root)
        return -EINVAL;
    OPENSSL_cleanse(root, WD_SECURITY_SHA384_BYTES);
    if (!exporter_ready(tls) || tls->channel != WD_SECURITY_CHANNEL_CONTROL || !tls->auth_claimed || tls->root_exported || !sid)
        return -EACCES;
    tls->root_exported = 1;
    int rc             = export_context(tls, WD_SECURITY_EXPORTER_ROOT, sid, WD_SECURITY_SID_BYTES, root);
    if (rc)
        OPENSSL_cleanse(root, WD_SECURITY_SHA384_BYTES);
    return rc;
}
int wd_security_tls_claim_binding(struct wd_security_tls* tls, int server) {
    if (!exporter_ready(tls) || tls->channel == WD_SECURITY_CHANNEL_CONTROL || tls->server != !!server || tls->bind_claimed)
        return -EACCES;
    tls->bind_claimed = 1;
    return 0;
}
int wd_security_tls_export_aux(struct wd_security_tls* tls, const struct wd_security_bind_ok_wire* binding,
                               unsigned char aux[WD_SECURITY_SHA384_BYTES]) {
    if (!aux)
        return -EINVAL;
    OPENSSL_cleanse(aux, WD_SECURITY_SHA384_BYTES);
    if (!exporter_ready(tls) || !tls->bind_claimed || !binding || (unsigned int)tls->channel != binding->channel_class)
        return -EACCES;
    int rc = export_context(tls, WD_SECURITY_EXPORTER_AUX, binding, sizeof(*binding), aux);
    if (rc)
        OPENSSL_cleanse(aux, WD_SECURITY_SHA384_BYTES);
    return rc;
}

size_t wd_security_tls_input_space(const struct wd_security_tls* tls) {
    return tls && !tls->failed && !tls->input_eof ? BIO_ctrl_get_write_guarantee(tls->network) : 0;
}

size_t wd_security_tls_output_pending(const struct wd_security_tls* tls) {
    return tls ? BIO_ctrl_pending(tls->network) : 0;
}

ssize_t wd_security_tls_feed(struct wd_security_tls* tls, const void* data, size_t size) {
    if (!tls || !data || !size || size > (size_t)SSIZE_MAX)
        return -EINVAL;
    if (tls->failed)
        return tls->failed;
    if (tls->input_eof)
        return -EPIPE;
    size_t space = wd_security_tls_input_space(tls);
    if (!space)
        return -EAGAIN;
    if (size > space)
        size = space;
    size_t written = 0;
    if (BIO_write_ex(tls->network, data, size, &written) != 1)
        return fail(tls, -EIO);
    return (ssize_t)written;
}

ssize_t wd_security_tls_drain(struct wd_security_tls* tls, void* data, size_t size) {
    if (!tls || !data || !size || size > (size_t)SSIZE_MAX)
        return -EINVAL;
    size_t pending = wd_security_tls_output_pending(tls);
    if (!pending)
        return -EAGAIN;
    if (size > pending)
        size = pending;
    size_t read = 0;
    if (BIO_read_ex(tls->network, data, size, &read) != 1)
        return fail(tls, -EIO);
    return (ssize_t)read;
}

int wd_security_tls_input_eof(struct wd_security_tls* tls) {
    if (!tls)
        return -EINVAL;
    if (tls->input_eof)
        return 0;
    if (BIO_shutdown_wr(tls->network) != 1)
        return fail(tls, -EIO);
    tls->input_eof = 1;
    return 0;
}

enum wd_security_tls_retry wd_security_tls_retry_operation(const struct wd_security_tls* tls) {
    return tls && !tls->failed ? tls->retry : WD_SECURITY_TLS_RETRY_NONE;
}

/* A void message callback cannot abort an SSL call mid-record. Reserve
 * enough headroom for the bounded BIO and record buffers before entering
 * OpenSSL; fail early rather than relying on a post-call overflow check. */
static int record_guard(struct wd_security_tls* tls) {
    if (tls->failed)
        return tls->failed;
    const uint64_t ceiling = WD_SECURITY_TLS_REKEY_HARD_RECORDS - WD_SECURITY_TLS_REKEY_RECORD_RESERVE;
    if (tls->usage.sent >= ceiling || tls->usage.received >= ceiling)
        return fail(tls, -EKEYEXPIRED);
    return 0;
}
void wd_security_tls_get_usage(const struct wd_security_tls* tls, struct wd_security_tls_usage* out) {
    if (out)
        *out = tls ? tls->usage : (struct wd_security_tls_usage){0};
}
int wd_security_tls_request_rekey(struct wd_security_tls* tls) {
    if (!wd_security_tls_channel(tls))
        return -EACCES;
    if (!tls->rekey_wait_peer && !tls->rekey_running)
        tls->rekey_force = 1;
    return 0;
}
uint64_t wd_security_tls_rekey_deadline(const struct wd_security_tls* tls) {
    return tls ? tls->rekey_deadline : 0;
}
int wd_security_tls_rekey_step(struct wd_security_tls* tls, uint64_t now) {
    if (!tls)
        return -EINVAL;
    if (tls->failed)
        return tls->failed;
    if (!tls->established || tls->closing || tls->closed)
        return 0;
    int rc = record_guard(tls);
    if (rc)
        return rc;
    const int pending = SSL_get_key_update_type(tls->ssl);
    const int request = !tls->rekey_wait_peer && (tls->rekey_force || tls->usage.sent >= WD_SECURITY_TLS_REKEY_SOFT_RECORDS ||
                                                  tls->usage.received >= WD_SECURITY_TLS_REKEY_SOFT_RECORDS);
    if (!tls->rekey_wait_peer && !tls->rekey_running && pending == SSL_KEY_UPDATE_NONE && !request)
    {
        tls->rekey_deadline = 0;
        return 0;
    }
    if (!tls->rekey_deadline)
        tls->rekey_deadline = now > UINT64_MAX - WD_SECURITY_TLS_REKEY_TIMEOUT_MS ? UINT64_MAX : now + WD_SECURITY_TLS_REKEY_TIMEOUT_MS;
    if (now >= tls->rekey_deadline)
        return fail(tls, -ETIMEDOUT);
    if (tls->retry != WD_SECURITY_TLS_RETRY_NONE)
        return 0;
    if (!tls->rekey_running)
    {
        if (pending == SSL_KEY_UPDATE_NONE && !request)
            return 0; /* await peer */
        /* Avoid a partially committed KeyUpdate under ordinary backpressure. */
        if (BIO_ctrl_get_write_guarantee(SSL_get_wbio(tls->ssl)) < SSL3_RT_MAX_TLS13_ENCRYPTED_LENGTH + SSL3_RT_HEADER_LENGTH)
            return -EAGAIN;
        if (pending == SSL_KEY_UPDATE_NONE)
        {
            if (SSL_key_update(tls->ssl, SSL_KEY_UPDATE_REQUESTED) != 1)
                return fail(tls, -EPROTO);
            tls->rekey_force     = 0;
            tls->rekey_wait_peer = 1;
        }
        else
        {
            /* The automatic response is normally emitted by SSL_write.
             * Explicitly schedule it so an idle/read-only channel also
             * progresses through SSL_do_handshake. */
            if (SSL_key_update(tls->ssl, pending) != 1)
                return fail(tls, -EPROTO);
        }
        tls->rekey_running = 1;
    }
    ERR_clear_error();
    rc = SSL_do_handshake(tls->ssl);
    if (tls->failed)
        return tls->failed;
    if (rc != 1)
    {
        int result = ssl_result(tls, rc, NULL);
        return result == 0 ? fail(tls, -EPROTO) : result;
    }
    tls->rekey_running = 0;
    if (SSL_get_key_update_type(tls->ssl) != SSL_KEY_UPDATE_NONE)
        return fail(tls, -EPROTO);
    if (!tls->rekey_wait_peer)
        tls->rekey_deadline = 0;
    return 1;
}
ssize_t wd_security_tls_read(struct wd_security_tls* tls, void* data, size_t size) {
    if (!tls || !data || !size || size > (size_t)SSIZE_MAX)
        return -EINVAL;
    if (tls->failed)
        return tls->failed;
    if (!tls->established || tls->closing || tls->rekey_running || tls->retry == WD_SECURITY_TLS_RETRY_WRITE)
        return -EAGAIN;
    if (tls->closed)
        return 0;
    int guard = record_guard(tls);
    if (guard)
        return guard;
    size_t read = 0;
    ERR_clear_error();
    const int rc = SSL_read_ex(tls->ssl, data, size, &read);
    if (tls->failed)
    {
        if (read)
            OPENSSL_cleanse(data, read);
        return tls->failed;
    }
    if (rc == 1)
    {
        tls->retry                  = WD_SECURITY_TLS_RETRY_NONE;
        tls->metrics.plaintext_read = wd_security_metric_add(tls->metrics.plaintext_read, read);
        return (ssize_t)read;
    }
    int       want_write = 0;
    const int result     = ssl_result(tls, rc, &want_write);
    tls->retry           = result == -EAGAIN && want_write ? WD_SECURITY_TLS_RETRY_READ : WD_SECURITY_TLS_RETRY_NONE;
    if (result == 0)
        tls->closed = 1;
    return result;
}

ssize_t wd_security_tls_write(struct wd_security_tls* tls, const void* data, size_t size) {
    if (!tls || !data || !size || size > (size_t)SSIZE_MAX)
        return -EINVAL;
    if (tls->failed)
        return tls->failed;
    if (tls->closing || tls->closed)
        return -EPIPE;
    if (!tls->established || tls->rekey_running || tls->retry == WD_SECURITY_TLS_RETRY_READ)
        return -EAGAIN;
    int guard = record_guard(tls);
    if (guard)
        return guard;
    if (size > SSL3_RT_MAX_PLAIN_LENGTH)
        size = SSL3_RT_MAX_PLAIN_LENGTH;
    if (tls->pending_write && tls->pending_write != size)
        return fail(tls, -EINVAL);
    /* Reserve a full maximum record before starting a new write. Otherwise
     * both peers can get stuck retrying partially committed writes with
     * their inbound BIOs full. Leave the read path available on backpressure.
     * An already outstanding SSL operation still has to be retried exactly. */
    if (!tls->pending_write &&
        BIO_ctrl_get_write_guarantee(SSL_get_wbio(tls->ssl)) < SSL3_RT_MAX_TLS13_ENCRYPTED_LENGTH + SSL3_RT_HEADER_LENGTH)
        return -EAGAIN;
    size_t written = 0;
    ERR_clear_error();
    const int rc = SSL_write_ex(tls->ssl, data, size, &written);
    if (tls->failed)
        return tls->failed;
    if (rc == 1)
    {
        tls->pending_write             = 0;
        tls->retry                     = WD_SECURITY_TLS_RETRY_NONE;
        tls->metrics.plaintext_written = wd_security_metric_add(tls->metrics.plaintext_written, written);
        return (ssize_t)written;
    }
    const int result   = ssl_result(tls, rc, NULL);
    tls->pending_write = result == -EAGAIN ? size : 0;
    tls->retry         = result == -EAGAIN ? WD_SECURITY_TLS_RETRY_WRITE : WD_SECURITY_TLS_RETRY_NONE;
    return result == 0 ? fail(tls, -EPIPE) : result;
}

int wd_security_tls_shutdown(struct wd_security_tls* tls) {
    if (!tls)
        return -EINVAL;
    if (tls->failed)
        return tls->failed;
    if (!tls->established)
        return -EINVAL;
    if (tls->retry != WD_SECURITY_TLS_RETRY_NONE || tls->rekey_running)
        return -EAGAIN;
    int guard = record_guard(tls);
    if (guard)
        return guard;
    tls->closing = 1;
    ERR_clear_error();
    const int rc = SSL_shutdown(tls->ssl);
    if (tls->failed)
        return tls->failed;
    if (rc == 1)
        return 1;
    if (rc == 0)
        return -EAGAIN;
    const int result = ssl_result(tls, rc, NULL);
    return result == 0 ? fail(tls, -EPROTO) : result;
}

void wd_security_tls_get_metrics(const struct wd_security_tls* tls, struct wd_security_tls_metrics* out) {
    if (!out)
        return;
    *out = tls ? tls->metrics : (struct wd_security_tls_metrics){0};
    if (tls)
    {
        out->sent_updates     = tls->usage.send_updates;
        out->received_updates = tls->usage.receive_updates;
    }
}
