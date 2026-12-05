#include "wd_security_kdf.h"

#include <errno.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <string.h>

static int expand(const struct wd_security_backend* backend, const unsigned char* root, const unsigned char* info, size_t info_size,
                  unsigned char* out, size_t size) {
    if (!out)
        return -EINVAL;
    int rc = -EINVAL;
    if (backend && root && info)
    {
        EVP_KDF_CTX* ctx      = EVP_KDF_CTX_new(backend->hkdf);
        int          mode     = EVP_KDF_HKDF_MODE_EXPAND_ONLY;
        char         digest[] = "SHA384";
        OSSL_PARAM params[] = {OSSL_PARAM_construct_int(OSSL_KDF_PARAM_MODE, &mode),
                               OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0),
                               OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, (void*)root, WD_SECURITY_SHA384_BYTES),
                               OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, (void*)info, info_size), OSSL_PARAM_construct_end()};
        rc                  = ctx && EVP_KDF_derive(ctx, out, size, params) == 1 ? 0 : -EIO;
        EVP_KDF_CTX_free(ctx);
    }
    if (rc)
        OPENSSL_cleanse(out, size);
    return rc;
}
static void version(unsigned char out[2]) {
    out[0] = (unsigned char)WD_SECURITY_PROTOCOL_VERSION;
    out[1] = (unsigned char)(WD_SECURITY_PROTOCOL_VERSION >> 8);
}
int wd_security_kdf_binding(const struct wd_security_backend* backend, const unsigned char root[WD_SECURITY_SHA384_BYTES],
                            const unsigned char sid[WD_SECURITY_SID_BYTES], unsigned char key[WD_SECURITY_SHA384_BYTES]) {
    unsigned char info[sizeof(WD_SECURITY_KDF_BINDING) - 1u + 2u + WD_SECURITY_SID_BYTES];
    if (!sid)
    {
        if (key)
            OPENSSL_cleanse(key, WD_SECURITY_SHA384_BYTES);
        return -EINVAL;
    }
    const size_t label = sizeof(WD_SECURITY_KDF_BINDING) - 1u;
    memcpy(info, WD_SECURITY_KDF_BINDING, label);
    version(info + label);
    memcpy(info + label + 2u, sid, WD_SECURITY_SID_BYTES);
    return expand(backend, root, info, sizeof(info), key, WD_SECURITY_SHA384_BYTES);
}
int wd_security_kdf_proof(const struct wd_security_backend* backend, const unsigned char key[WD_SECURITY_SHA384_BYTES],
                          const struct wd_security_bind_ok_wire* binding, const unsigned char aux[WD_SECURITY_SHA384_BYTES],
                          unsigned char proof[WD_SECURITY_SHA384_BYTES]) {
    if (!proof)
        return -EINVAL;
    int rc = -EINVAL;
    if (backend && key && binding && aux)
    {
        unsigned char ver[2];
        version(ver);
        char         digest[] = "SHA384";
        OSSL_PARAM   params[] = {OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest, 0), OSSL_PARAM_construct_end()};
        EVP_MAC_CTX* ctx      = EVP_MAC_CTX_new(backend->hmac);
        size_t       size     = 0;
        rc = ctx && EVP_MAC_init(ctx, key, WD_SECURITY_SHA384_BYTES, params) == 1 &&
                     EVP_MAC_update(ctx, (const unsigned char*)WD_SECURITY_BIND_PROOF, sizeof(WD_SECURITY_BIND_PROOF) - 1u) == 1 &&
                     EVP_MAC_update(ctx, ver, sizeof(ver)) == 1 &&
                     EVP_MAC_update(ctx, (const unsigned char*)binding, sizeof(*binding)) == 1 &&
                     EVP_MAC_update(ctx, aux, WD_SECURITY_SHA384_BYTES) == 1 &&
                     EVP_MAC_final(ctx, proof, &size, WD_SECURITY_SHA384_BYTES) == 1 && size == WD_SECURITY_SHA384_BYTES
                 ? 0
                 : -EIO;
        EVP_MAC_CTX_free(ctx);
    }
    if (rc)
        OPENSSL_cleanse(proof, WD_SECURITY_SHA384_BYTES);
    return rc;
}
void wd_security_udp_material_clear(struct wd_security_udp_material* material) {
    if (material)
        OPENSSL_cleanse(material, sizeof(*material));
}
int wd_security_kdf_udp(const struct wd_security_backend* backend, const unsigned char root[WD_SECURITY_SHA384_BYTES],
                        const unsigned char sid[WD_SECURITY_SID_BYTES], enum wd_security_udp_domain domain,
                        enum wd_security_direction direction, uint32_t epoch, struct wd_security_udp_material* out) {
    if (!out)
        return -EINVAL;
    wd_security_udp_material_clear(out);
    if (!sid || (domain != WD_SECURITY_UDP_DOMAIN_MAIN && domain != WD_SECURITY_UDP_DOMAIN_MTU) ||
        (direction != WD_SECURITY_DIRECTION_SERVER_TO_CLIENT && direction != WD_SECURITY_DIRECTION_CLIENT_TO_SERVER))
        return -EINVAL;
    unsigned char info[2u + WD_SECURITY_SID_BYTES + 2u + 4u];
    version(info);
    memcpy(info + 2u, sid, WD_SECURITY_SID_BYTES);
    info[2u + WD_SECURITY_SID_BYTES] = (unsigned char)domain;
    info[3u + WD_SECURITY_SID_BYTES] = (unsigned char)direction;
    for (size_t i = 0; i < 4u; ++i)
        info[4u + WD_SECURITY_SID_BYTES + i] = (unsigned char)(epoch >> (8u * i));
    unsigned char key_info[sizeof(WD_SECURITY_KDF_UDP_KEY) - 1u + sizeof(info)];
    unsigned char iv_info[sizeof(WD_SECURITY_KDF_UDP_IV) - 1u + sizeof(info)];
    memcpy(key_info, WD_SECURITY_KDF_UDP_KEY, sizeof(WD_SECURITY_KDF_UDP_KEY) - 1u);
    memcpy(key_info + sizeof(WD_SECURITY_KDF_UDP_KEY) - 1u, info, sizeof(info));
    memcpy(iv_info, WD_SECURITY_KDF_UDP_IV, sizeof(WD_SECURITY_KDF_UDP_IV) - 1u);
    memcpy(iv_info + sizeof(WD_SECURITY_KDF_UDP_IV) - 1u, info, sizeof(info));
    int rc = expand(backend, root, key_info, sizeof(key_info), out->key, sizeof(out->key));
    if (!rc)
        rc = expand(backend, root, iv_info, sizeof(iv_info), out->iv, sizeof(out->iv));
    if (rc)
        wd_security_udp_material_clear(out);
    return rc;
}
void wd_security_kdf_nonce(const struct wd_security_udp_material* material, uint64_t packet_number,
                           unsigned char nonce[WD_SECURITY_UDP_NONCE_BYTES]) {
    memcpy(nonce, material->iv, WD_SECURITY_UDP_NONCE_BYTES);
    for (size_t i = 0; i < 8u; ++i)
        nonce[4u + i] ^= (unsigned char)(packet_number >> (8u * i));
}
