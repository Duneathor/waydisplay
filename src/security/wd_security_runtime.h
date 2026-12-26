#pragma once
#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_security.h"
#include "wd_security_auth_pool.h"
#include "wd_security_tls.h"

#include <netinet/in.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Process-lifetime security resources. Construct before opening network
 * listeners/connections; destroy only after all socket owners and registries
 * retire, outside the active network loop. No provisioning or socket I/O.
 * Constructors return negative errno and publish only fully initialized state. */
struct wd_security_runtime;
int wd_security_runtime_server_create(struct wd_security_runtime** out);
int wd_security_runtime_client_create(struct wd_security_runtime** out, const char* endpoint);
/* Borrowed protected storage descriptor, useful for isolated local tests. */
int                                  wd_security_runtime_server_load(struct wd_security_runtime** out, int root);
int                                  wd_security_runtime_client_load(struct wd_security_runtime** out, int root, const char* endpoint);
void                                 wd_security_runtime_destroy(struct wd_security_runtime* runtime);
const struct wd_security_backend*    wd_security_runtime_backend(const struct wd_security_runtime* runtime);
const struct wd_security_tls_server* wd_security_runtime_server_profile(const struct wd_security_runtime* runtime);
struct wd_security_auth_pool*        wd_security_runtime_auth_pool(const struct wd_security_runtime* runtime);
const struct wd_security_pin*        wd_security_runtime_client_pin(const struct wd_security_runtime* runtime);

int wd_security_runtime_client_matches(const struct wd_security_runtime* runtime, const struct wd_endpoint* peer);

#ifdef __cplusplus
}
#endif
