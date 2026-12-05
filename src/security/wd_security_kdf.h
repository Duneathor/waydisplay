#pragma once

#include "waydisplay/wd_protocol.h"
#include "wd_security_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Internal deterministic primitives for the authenticated session owner and
 * specification vectors. Root and aux inputs in production come only from
 * verified TLS exporters. Output buffers must not overlap inputs. */
struct wd_security_udp_material {
    unsigned char key[WD_SECURITY_UDP_KEY_BYTES];
    unsigned char iv[WD_SECURITY_UDP_NONCE_BYTES];
};
int  wd_security_kdf_binding(const struct wd_security_backend* backend, const unsigned char root[WD_SECURITY_SHA384_BYTES],
                             const unsigned char sid[WD_SECURITY_SID_BYTES], unsigned char key[WD_SECURITY_SHA384_BYTES]);
int  wd_security_kdf_proof(const struct wd_security_backend* backend, const unsigned char key[WD_SECURITY_SHA384_BYTES],
                           const struct wd_security_bind_ok_wire* binding, const unsigned char aux[WD_SECURITY_SHA384_BYTES],
                           unsigned char proof[WD_SECURITY_SHA384_BYTES]);
int  wd_security_kdf_udp(const struct wd_security_backend* backend, const unsigned char root[WD_SECURITY_SHA384_BYTES],
                         const unsigned char sid[WD_SECURITY_SID_BYTES], enum wd_security_udp_domain domain,
                         enum wd_security_direction direction, uint32_t epoch, struct wd_security_udp_material* out);
void wd_security_udp_material_clear(struct wd_security_udp_material* material);
/* Encoding only: production packet owner enforces usage ceilings separately. */
void wd_security_kdf_nonce(const struct wd_security_udp_material* material, uint64_t packet_number,
                           unsigned char nonce[WD_SECURITY_UDP_NONCE_BYTES]);

#ifdef __cplusplus
}
#endif
