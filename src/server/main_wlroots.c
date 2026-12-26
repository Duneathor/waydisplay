#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_log.h"
#include "wd_server.h"
#include "wd_server_cli.h"

#if WAYDISPLAY_HAVE_PIPEWIRE_AUDIO_CAPTURE
#include "wd_audio_capture.h"
#endif
#include <stdio.h>
#include <stdlib.h>

static void usage(const char* argv0) {
    fprintf(stderr,
            "Usage:\n"
            "  %s [options]\n\n"
            "Options:\n"
            "  -v, --verbose                Enable routine diagnostics (default: errors and lifecycle status)\n"
            "  --listen-ipv6 <IPv6>          Bind TCP and UDP on IPv6 only\n"
            "  --listen-ipv4 <IPv4>          Bind address, default %s\n"
            "  --tcp-port <N>               TCP control port, default %u\n"
            "  --udp-port <N>               UDP tile source port, defaults to --tcp-port (0 selects a free port)\n"
            "  --keyboard-layout LIST       XKB layout(s), e.g. us,de\n"
            "  --keyboard-variant LIST      XKB variant(s), e.g. intl\n"
            "  --keyboard-options LIST      XKB options, e.g. grp:alt_shift_toggle\n"
            "  --launch-command <command>   Command launched in the compositor, default %s\n"
            "  --display-size <WxH>         Virtual output size, default %ux%u\n"
            "  --output-scale <N>           Output scale, default %.2f\n"
            "  --compositor-renderer <auto|gles2|vulkan|pixman>\n"
            "  --video-encoder <off|auto|software|vaapi|nvenc|nvenc-upload>\n"
            "  --send-file PATH             Offer this file to the peer (1 GiB maximum)\n"
            "  --receive-file PATH          Resume into PATH.waydisplay-part, never replace PATH\n"
            "  --security <off|lite|full>   Off, password-only plaintext, or encrypted\n"
            "  --help, -h                      Show this help\n\n"
            "Tile policy, Xwayland, and xdg-dialog behavior are configured in wd_config.h.\n\n"
            "Examples:\n"
            "  %s --listen-ipv4 0.0.0.0 --tcp-port %u --launch-command %s\n"
            "  %s --output-scale 1.25 --display-size 1366x768 --launch-command konsole\n",
            argv0, WD_SERVER_DEFAULT_LISTEN_IPV4, WD_DEFAULT_TCP_PORT, WD_SERVER_DEFAULT_APP_COMMAND, WD_DISPLAY_WIDTH, WD_DISPLAY_HEIGHT,
            WD_SERVER_DEFAULT_OUTPUT_SCALE, argv0, WD_DEFAULT_TCP_PORT, WD_SERVER_DEFAULT_APP_COMMAND, argv0);
}

int main(int argc, char** argv) {
    struct wd_server_cli_options          options;
    char                                  error_message[256] = {0};
    const enum wd_server_cli_parse_result parse_result =
        wd_server_cli_parse_args(argc, argv, &options, error_message, sizeof(error_message));
    if (parse_result == WD_SERVER_CLI_HELP)
    {
        usage(argv[0]);
        return 0;
    }
    if (parse_result != WD_SERVER_CLI_OK)
    {
        if (error_message[0] != '\0')
        {
            fprintf(stderr, "%s\n", error_message);
        }
        usage(argv[0]);
        return 1;
    }

    if ((options.layout && setenv("XKB_DEFAULT_LAYOUT", options.layout, 1)) ||
        (options.variant && setenv("XKB_DEFAULT_VARIANT", options.variant, 1)) ||
        (options.xkb_options && setenv("XKB_DEFAULT_OPTIONS", options.xkb_options, 1)))
    {
        perror("XKB configuration");
        return 1;
    }
    wd_log_set_verbose(options.verbose);

    if (wd_server_cli_apply_renderer(&options) != 0)
    {
        perror("configure WLR_RENDERER");
        return 1;
    }

    const struct wd_server_config config = {
        .security_policy                 = options.security_policy,
        .tcp_port                        = options.tcp_port,
        .udp_port                        = options.udp_port,
        .listen_address                  = options.listen_address,
        .file_path                       = options.file_path,
        .file_send                       = options.file_send,
        .app_command                     = options.app_command,
        .output_scale                    = options.output_scale,
        .display_width                   = options.display_width,
        .display_height                  = options.display_height,
        .tile_width                      = WD_TILE_WIDTH,
        .tile_height                     = WD_TILE_HEIGHT,
        .enable_xwayland                 = WD_SERVER_DEFAULT_ENABLE_XWAYLAND != 0,
        .enable_xdg_dialog               = WD_SERVER_DEFAULT_ENABLE_XDG_DIALOG != 0,
        .video_encoder_backend           = options.video_encoder_backend,
        .tile_compression_benchmark_mode = (uint8_t)WD_SERVER_TILE_COMPRESSION_BENCHMARK_MODE_DEFAULT,
    };
    struct wd_server* server      = wd_server_create(&config);
    const bool        initialized = server != NULL;
    const int         rc          = initialized ? wd_server_run(server) : 1;
    wd_server_free(server);
#if WAYDISPLAY_HAVE_PIPEWIRE_AUDIO_CAPTURE
    wd_audio_capture_shutdown_process();
#endif
    if (!initialized)
    {
        fprintf(stderr, "WayDisplay: server initialization failed; use -v for diagnostics.\n");
        return 1;
    }
    if (rc == 0)
    {
        wd_log_status("server stopped");
    }
    else
    {
        fprintf(stderr, "WayDisplay: server failed during startup or execution; use -v for diagnostics.\n");
    }
    return rc;
}
