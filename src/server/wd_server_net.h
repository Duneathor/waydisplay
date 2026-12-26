#pragma once

#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_security_policy.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_server;
struct wd_tcp_message;
struct wd_server_config_payload;
/* Established application dispatch, independent of the receiving socket.
 * Caller must authorize the current session before calling. The publication
 * callback runs under net->lock and must use that session's transport. */
typedef bool (*wd_server_control_config_fn)(struct wd_server* server);
/* Secure queue publication under net->lock. Failure requires generation
 * retirement outside the lock; never shuts down a borrowed TLS descriptor. */
bool wd_server_send_secure_config_locked(struct wd_server* server);
bool wd_server_dispatch_established_control(struct wd_server* server, struct wd_server_config_payload* cfg, uint16_t selected_udp_payload,
                                            const struct wd_tcp_message* message, wd_server_control_config_fn publish_config_locked);

bool  wd_net_init(struct wd_server* server, uint16_t tcp_port, uint16_t udp_port, struct wd_endpoint listen_address,
                  enum wd_security_policy security_policy);
bool  wd_net_wait_until_ready(struct wd_server* server);
void  wd_net_destroy(struct wd_server* server);
void* wd_net_thread_main(void* arg);

/* Called by network threads after releasing the network-state lock. */
void wd_server_wake_input(struct wd_server* server);

#ifdef __cplusplus
}
#endif
