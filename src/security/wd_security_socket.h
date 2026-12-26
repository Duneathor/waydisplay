#pragma once

#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_net.h"
#include "wd_security_tls.h"

#include <poll.h>

/* Single execution owner, no raw socket sender may share this descriptor.
 * TLS is borrowed; the enclosing channel owns its destruction. */
struct wd_security_socket {
    struct wd_security_tls*        tls;
    int                            fd;
    size_t                         output_size, output_offset;
    uint64_t                       output_deadline;
    struct wd_security_tcp_metrics metrics;
    unsigned char                  output[WD_SECURITY_TCP_IO_CHUNK_BYTES];
};
/* Move fd, TLS state and any outstanding ciphertext as one unit. */
void     wd_security_socket_move(struct wd_security_socket* destination, struct wd_security_socket* source);
uint64_t wd_security_after(uint64_t now, uint64_t duration);
uint64_t wd_security_ms_ns(uint64_t ms);
uint64_t wd_security_earlier(uint64_t a, uint64_t b);
int      wd_security_socket_validate(int fd, struct wd_endpoint* address);
void     wd_security_socket_close(struct wd_security_socket* s);
size_t   wd_security_socket_pending(const struct wd_security_socket* s);
short    wd_security_socket_events(const struct wd_security_socket* s, int receive);
int      wd_security_socket_output(struct wd_security_socket* s, uint64_t now);
int      wd_security_socket_input(struct wd_security_socket* s);
void     wd_security_socket_arm(struct wd_security_socket* s, uint64_t now);

void wd_security_socket_get_metrics(const struct wd_security_socket* s, struct wd_security_tcp_metrics* out);
