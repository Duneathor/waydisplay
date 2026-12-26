#pragma once

#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_security_policy.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum wd_server_cli_parse_result {
    WD_SERVER_CLI_ERROR = -1,
    WD_SERVER_CLI_OK    = 0,
    WD_SERVER_CLI_HELP  = 1,
};

struct wd_server_cli_options {
    const char *            layout, *variant, *xkb_options;
    bool                    verbose;
    enum wd_security_policy security_policy;
    const char*             file_path;
    bool                    file_send;
    const char*             app_command;
    struct wd_endpoint      listen_address;
    uint16_t                tcp_port;
    uint16_t                udp_port;
    double                  output_scale;
    uint32_t                display_width;
    uint32_t                display_height;
    const char*             renderer_name;
    bool                    renderer_explicit;
    const char*             video_encoder_backend;
};

bool wd_server_cli_parse_u16(const char* text, uint16_t minimum, uint16_t maximum, uint16_t* value);
bool wd_server_cli_parse_size(const char* text, uint32_t maximum_width, uint32_t maximum_height, uint32_t* width, uint32_t* height);
bool wd_server_cli_parse_scale(const char* text, double minimum, double maximum, double* value);
bool wd_server_cli_parse_ipv4(const char* text, struct in_addr* address);
bool wd_server_cli_tile_grid_fits(uint32_t width, uint32_t height, uint16_t tile_width, uint16_t tile_height, uint32_t maximum_tiles);

/* Apply CLI renderer selection without discarding an inherited WLR_RENDERER. */
int wd_server_cli_apply_renderer(const struct wd_server_cli_options* options);

enum wd_server_cli_parse_result wd_server_cli_parse_args(int argc, char* const* argv, struct wd_server_cli_options* options,
                                                         char* error_message, size_t error_message_size);

#ifdef __cplusplus
}
#endif
