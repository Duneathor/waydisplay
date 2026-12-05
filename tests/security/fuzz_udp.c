#include "../test_check.h"
#include "wd_security_udp_internal.h"

#include <errno.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (!size || size > WD_SECURITY_UDP_DATAGRAM_WIRE_MAX)
        return 0;
    struct wd_security_backend*     backend = NULL;
    struct wd_security_udp *        tx = NULL, *rx = NULL;
    struct wd_security_udp_material material = {0};
    /* Synthetic test-only keys; no production session or external traffic. */
    WD_TEST_CHECK(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK);
    WD_TEST_CHECK(!wd_security_udp_epoch_new(&tx, backend, NULL, &material, WD_SECURITY_UDP_DOMAIN_MAIN,
                                             WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_SEAL, 0, 100));
    WD_TEST_CHECK(!wd_security_udp_epoch_new(&rx, backend, NULL, &material, WD_SECURITY_UDP_DOMAIN_MAIN,
                                             WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, 0, 100));
    uint8_t  token[WD_SECURITY_PATH_TOKEN_BYTES] = {0};
    uint8_t  valid[sizeof(token) + WD_SECURITY_UDP_OVERHEAD_BYTES], mutated[sizeof(valid)];
    uint8_t* plain = malloc(WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX);
    WD_TEST_CHECK(plain);
    size_t                        written = 0, length = 0;
    struct wd_security_udp_packet packet;
    const unsigned                allow = WD_SECURITY_UDP_CLASS_MASK(WD_SECURITY_UDP_MAIN_CHALLENGE);
    memcpy(token, data, size < sizeof(token) ? size : sizeof(token));
    WD_TEST_CHECK(!wd_security_udp_seal(tx, WD_SECURITY_UDP_MAIN_CHALLENGE, token, sizeof(token), valid, sizeof(valid), &length, 100));
    /* Raw envelope input, followed by a guaranteed-invalid mutation of an
     * authenticated frame. Keep these on separate epochs to avoid accidental
     * successful raw inputs affecting the structured replay assertion. */
    int rc = wd_security_udp_open(rx, allow, data, size, plain, WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX, &written, &packet, 100);
    if (rc)
        WD_TEST_CHECK(!written && !packet.packet_class);
    else
        WD_TEST_CHECK(written == sizeof(token));
    wd_security_udp_destroy(rx);
    rx = NULL;
    WD_TEST_CHECK(!wd_security_udp_epoch_new(&rx, backend, NULL, &material, WD_SECURITY_UDP_DOMAIN_MAIN,
                                             WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, 0, 100));
    memcpy(mutated, valid, length);
    mutated[data[0] % length] ^= 1u;
    const size_t capacity = size > 1 && (data[1] & 1u) ? data[1] % sizeof(token) : sizeof(token);
    rc                    = wd_security_udp_open(rx, allow, mutated, length, plain, capacity, &written, &packet, 100);
    WD_TEST_CHECK(rc < 0 && !written && !packet.packet_class);
    if (rc == -EBADMSG)
        for (size_t i = 0; i < sizeof(token); ++i)
            WD_TEST_CHECK(!plain[i]);
    WD_TEST_CHECK(!wd_security_udp_open(rx, allow, valid, length, plain, sizeof(token), &written, &packet, 100));
    WD_TEST_CHECK(written == sizeof(token) && !memcmp(token, plain, written) && packet.number == 0);
    WD_TEST_CHECK(wd_security_udp_open(rx, allow, valid, length, plain, sizeof(token), &written, &packet, 100) == -EALREADY);
    WD_TEST_CHECK(!written && !packet.packet_class);
    free(plain);
    wd_security_udp_destroy(rx);
    wd_security_udp_destroy(tx);
    wd_security_udp_material_clear(&material);
    wd_security_backend_destroy(backend);
    return 0;
}
