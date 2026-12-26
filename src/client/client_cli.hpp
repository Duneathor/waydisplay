#pragma once

#include "waydisplay/wd_security_policy.h"
#include "waydisplay/wd_protocol.h"

#include <cstdint>
#include <string>

namespace waydisplay {

enum class ClientCliParseResult {
    Ok,
    Help,
    Error,
};

struct ClientCliOptions {
    bool               verbose              = false;
    wd_security_policy security_policy      = wd_security_policy_default();
    int                security_password_fd = -1;
    const char*        file_path            = nullptr;
    bool               file_send            = false;
    std::string        server_host;
    uint16_t           tcp_port                = 0;
    uint8_t            tile_transport          = WD_TILE_AUTO;
    bool               client_udp_port_explicit = false;
    uint16_t           client_udp_port         = 0;
    uint16_t           desired_width           = 0;
    uint16_t           desired_height          = 0;
    uint16_t           requested_session_fps   = 0;
    uint32_t           link_cap_kib_per_second = 0;
    uint8_t            video_mode              = 0;
    uint32_t           video_codec_mask        = 0;
    uint8_t            video_decoder_mode      = 0;
    bool               disable_vsync           = false;
    bool               show_stats               = false;
    bool               force_audio              = false;
    bool               disable_audio           = false;
};

ClientCliParseResult client_cli_parse(int argc, const char* const* argv, ClientCliOptions& options, std::string* error_message = nullptr);

} // namespace waydisplay
