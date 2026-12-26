#pragma once
#include "waydisplay/wd_endpoint.h"
#include "wd_security_control.h"

/* Internal control/path interface. No application dispatch of security frames.
 * All queries and mutations serialized by the authenticated network owner. */
struct wd_security_path_info {
    struct wd_endpoint peer;
    uint16_t client_port, server_port; /* host byte order */
    int      server, offered, proven, confirmed, retired, ack_seen;
    uint64_t deadline_ms;
};
int wd_security_control_path_info(const struct wd_security_control* c, enum wd_security_udp_domain domain,
                                  struct wd_security_path_info* info);
int wd_security_control_path_offer(struct wd_security_control* c, enum wd_security_udp_domain domain, uint16_t server_port,
                                   uint64_t now_ns);
int wd_security_control_path_proven(struct wd_security_control* c, enum wd_security_udp_domain domain, uint64_t now_ms);
int wd_security_control_path_confirm(struct wd_security_control* c, enum wd_security_udp_domain domain, uint64_t now_ns);
/* Retiring MAIN closes the session; retiring MTU can never authorize it again. */
void wd_security_control_path_retire(struct wd_security_control* c, enum wd_security_udp_domain domain);

struct wd_security_path;
void     wd_security_control_path_attach(struct wd_security_control* c, enum wd_security_udp_domain domain, struct wd_security_path* path);
void     wd_security_path_retire_keys(struct wd_security_path* path);
uint64_t wd_security_path_rekey_deadline(const struct wd_security_path* path);
int      wd_security_path_rekey_service(struct wd_security_path* path, uint64_t now_ns);
int      wd_security_path_rekey_receive(struct wd_security_path* path, uint16_t type, const void* payload, uint64_t now_ms);
int      wd_security_control_queue_rekey(struct wd_security_control* c, uint16_t type, const void* payload, size_t size, uint64_t now_ns);
void     wd_security_path_rekey_activated(struct wd_security_path* path, const void* payload);
