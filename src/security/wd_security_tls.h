#pragma once
#include "wd_security_identity.h"
#include "wd_security_telemetry.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_security_tls_server;
struct wd_security_tls;

/* Immutable listener profile, reusable for independent connections. The SSL
 * objects retain their own reference to its SSL_CTX. All connection operations
 * (including BIO operations and destruction) belong to one execution owner.
 * Neither object owns a socket or submits I/O. No application authentication
 * or channel authorization is implied by successful TLS establishment. */
int  wd_security_tls_server_create(struct wd_security_tls_server** out, EVP_PKEY* key, X509* cert);
void wd_security_tls_server_destroy(struct wd_security_tls_server* server);
int  wd_security_tls_accept(struct wd_security_tls** out, const struct wd_security_tls_server* server, uint64_t now_ms);
int  wd_security_tls_connect(struct wd_security_tls** out, enum wd_security_channel_class channel, const struct wd_security_pin* pin,
                             uint64_t now_ms);
void wd_security_tls_destroy(struct wd_security_tls* tls);

/* Caller supplies monotonic milliseconds. Fixed absolute handshake deadline;
 * check even when no socket is ready. 1 = established, -EAGAIN = pending,
 * other negative errno = terminal failure. No plaintext is exposed before
 * complete profile verification. */
int                            wd_security_tls_handshake(struct wd_security_tls* tls, uint64_t now_ms);
uint64_t                       wd_security_tls_deadline(const struct wd_security_tls* tls);
enum wd_security_channel_class wd_security_tls_channel(const struct wd_security_tls* tls);
/* Single-use control auth claim; rejects wrong role, non-control and unverified TLS. */
int wd_security_tls_claim_auth(struct wd_security_tls* tls, int server);

/* Internal exporter/claim interfaces. Root is invoked only by authenticated
 * control ownership after AUTH_OK; auxiliary export binds its verified ALPN.
 * No raw SSL handle or TLS traffic keys escape the adapter. */
int wd_security_tls_export_root(struct wd_security_tls* tls, const unsigned char sid[WD_SECURITY_SID_BYTES],
                                unsigned char root[WD_SECURITY_SHA384_BYTES]);
int wd_security_tls_claim_binding(struct wd_security_tls* tls, int server);
int wd_security_tls_export_aux(struct wd_security_tls* tls, const struct wd_security_bind_ok_wire* binding,
                               unsigned char aux[WD_SECURITY_SHA384_BYTES]);

/* Bounded BIO pair. Feed received ciphertext, drain generated ciphertext into
 * caller-owned retained send buffers. A positive return consumes that prefix;
 * -EAGAIN means no progress. Drained bytes MUST NOT be discarded on retry or
 * cancellation: retain until sent, or close the entire connection. */
/* KeyUpdate service on the same exclusive owner as read/write, after BIO
 * progress. 1 = progress, 0 = idle, -EAGAIN = pending, other negative = fatal.
 * Call on every socket step, including idle deadlines. A requested rotation
 * is also useful for trusted early policy and testing without millions of records. */
int      wd_security_tls_request_rekey(struct wd_security_tls* tls);
int      wd_security_tls_rekey_step(struct wd_security_tls* tls, uint64_t now_ms);
uint64_t wd_security_tls_rekey_deadline(const struct wd_security_tls* tls);
struct wd_security_tls_usage {
    uint64_t sent, received, send_updates, receive_updates;
};
void wd_security_tls_get_usage(const struct wd_security_tls* tls, struct wd_security_tls_usage* out);

size_t  wd_security_tls_input_space(const struct wd_security_tls* tls);
size_t  wd_security_tls_output_pending(const struct wd_security_tls* tls);
ssize_t wd_security_tls_feed(struct wd_security_tls* tls, const void* data, size_t size);
ssize_t wd_security_tls_drain(struct wd_security_tls* tls, void* data, size_t size);
/* Signal TCP EOF after feeding all received bytes. Missing close_notify is a
 * truncation error, not clean application EOF. */
int wd_security_tls_input_eof(struct wd_security_tls* tls);

/* Plaintext operations: positive byte count, -EAGAIN on retry, 0 on verified
 * close_notify (read only), other negative errno on failure. Writes consume at
 * most one TLS plaintext record. After a write returns -EAGAIN with an SSL
 * operation outstanding, retry with identical bytes/length before attempting
 * another SSL operation; the address may change. A read blocked on TLS output
 * must likewise be retried with the same buffer/size before another operation.
 * A read waiting only for peer input does not block independent writes.
 * Owner keeps the application queue cursor stable; never drop a pending write.
 * Feed/drain may always progress the BIOs independently of plaintext retries. */
enum wd_security_tls_retry {
    WD_SECURITY_TLS_RETRY_NONE,
    WD_SECURITY_TLS_RETRY_READ,
    WD_SECURITY_TLS_RETRY_WRITE,
};
/* Which application operation must be retried before another SSL operation.
 * Inspect this after -EAGAIN; NONE permits other application operations. */
enum wd_security_tls_retry wd_security_tls_retry_operation(const struct wd_security_tls* tls);
ssize_t                    wd_security_tls_read(struct wd_security_tls* tls, void* data, size_t size);
ssize_t                    wd_security_tls_write(struct wd_security_tls* tls, const void* data, size_t size);
/* Call after application traffic is drained. 1 = both close alerts exchanged;
 * still drain ciphertext before closing the socket. -EAGAIN = retry. Owner
 * must enforce a bounded shutdown deadline. Fatal errors require abort/free. */
int wd_security_tls_shutdown(struct wd_security_tls* tls);

void wd_security_tls_get_metrics(const struct wd_security_tls* tls, struct wd_security_tls_metrics* out);

#ifdef __cplusplus
}
#endif
