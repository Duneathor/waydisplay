#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_security.h"
#include "../test_check.h"

#include <array>
#include <cstring>

int main() {
    // Validate the independent security framing and fixed field offsets in a
    // crypto-disabled build as well. No native integer serialization.
    static_assert(WD_PROTOCOL_VERSION == 2u);
    static_assert(WD_SECURITY_PROTOCOL_VERSION == 1u);
    static_assert(WD_SECURITY_TCP_MAGIC == 0x43534457u);
    static_assert(WD_SECURITY_UDP_MAGIC == 0x4457u);
    static_assert(WD_SECURITY_UDP_OVERHEAD_BYTES == 32u);
    static_assert(WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX == 65475u);
    static_assert(WD_SECURITY_TCP_PAYLOAD_WIRE_MAX == 1026u);
    static_assert(WD_SECURITY_MSG_AUTH_REQUEST == 1 && WD_SECURITY_MSG_REKEY_REQUEST == 11);
    static_assert(WD_SECURITY_CHANNEL_CONTROL == 1 && WD_SECURITY_CHANNEL_AUDIO == 5);
    static_assert(WD_SECURITY_UDP_TILE == 1 && WD_SECURITY_UDP_MTU_RESPONSE == 7);
    static_assert(WD_SECURITY_UDP_DOMAIN_MAIN == 1 && WD_SECURITY_UDP_DOMAIN_MTU == 2);
    static_assert(WD_SECURITY_DIRECTION_SERVER_TO_CLIENT == 1 && WD_SECURITY_DIRECTION_CLIENT_TO_SERVER == 2);
    static_assert(offsetof(wd_security_tcp_header_wire, payload_size_le) == 8);
    static_assert(offsetof(wd_security_bind_ok_wire, instance_le) == 17);
    static_assert(offsetof(wd_security_path_offer_wire, client_port_le) == 19);
    static_assert(offsetof(wd_security_rekey_transition_wire, next_epoch_le) == 22);
    static_assert(offsetof(wd_security_rekey_request_wire, current_epoch_le) == 18);

    const wd_security_tcp_header_wire auth_header = {{'W', 'D', 'S', 'C'}, {1, 0}, {1, 0}, {5, 0, 0, 0}};
    const std::array<uint8_t, 12> auth_bytes = {0x57, 0x44, 0x53, 0x43, 1, 0, 1, 0, 5, 0, 0, 0};
    WD_TEST_CHECK(std::memcmp(&auth_header, auth_bytes.data(), auth_bytes.size()) == 0);
    const wd_security_udp_header_wire udp_header = {{'W', 'D'}, 1, WD_SECURITY_UDP_TILE,
                                                  {2, 0, 0, 0}, {0x34, 0x12, 0, 0, 0, 0, 0, 0}};
    const std::array<uint8_t, 16> udp_bytes = {0x57, 0x44, 1, 1, 2, 0, 0, 0, 0x34, 0x12, 0, 0, 0, 0, 0, 0};
    WD_TEST_CHECK(std::memcmp(&udp_header, udp_bytes.data(), udp_bytes.size()) == 0);
    return 0;
}
