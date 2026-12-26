#define SDL_MAIN_HANDLED
#include "media.hpp"
#include <SDL3/SDL_main.h>
#include "../test_check.h"

using namespace waydisplay;

static void checkPlayback() {
    wd_server_config_payload c{};
    c.session_id = 1;
    c.connection_token = 42;
    c.media_clock_id = 3;
    c.audio_channels = 2;
    c.audio_frame_samples = 960;
    wd_audio_config_payload config{1, 42, 2, 3, WD_AUDIO_CODEC_OPUS, 48000, 2, 0, 960, 0, 64000};
    Playback device;
    WD_TEST_CHECK(device.open());
    device.configure(config, sizeof(config), c);
    // A 20 ms Opus silence packet, decoded by the bundled library.
    uint8_t bytes[]{0xf8, 0xff, 0xfe};
    wd_audio_packet_payload_header h{1, 42, 2, 3, 1, 0, 960, 0, sizeof(bytes)};
    wd_client_stats_payload stats{};
    auto send = [&] { device.packet(h, bytes, sizeof(h) + h.data_size, stats); };
    send();
    send();
    WD_TEST_CHECK(stats.audio_packets_rx == 1 && !stats.audio_decode_failed);
    h.sequence = 3;
    h.pts_samples = 1920;
    send();
    WD_TEST_CHECK(stats.audio_packets_rx == 2 && stats.audio_discontinuities == 1);
    h.flags = WD_AUDIO_PACKET_END_OF_STREAM;
    h.duration_samples = h.data_size = 0;
    send();
    ++h.connection_token;
    bool rejected = false;
    try { send(); } catch (const std::runtime_error&) { rejected = true; }
    WD_TEST_CHECK(rejected);
}

static void checkSelection() {
    Clipboard clipboard;
    WD_TEST_CHECK(!clipboard.enabled);
    clipboard.enabled = true;
    wd_server_config_payload config{};
    config.session_id = 1;
    config.connection_token = 42;
    uint8_t data[128]{};
    uint8_t text[]{'a', 0xe2, 0x82, 0xac};
    uint32_t bytes = 0;
    WD_TEST_CHECK(wd_selection_payload_encode(1, 42, WD_SELECTION_MIME_TEXT_UTF8, text, sizeof(text), data, sizeof(data), &bytes));
    // Validate synthetic frames only. Never read or write the system clipboard.
    clipboard.receive(data, bytes, config);
    ++config.connection_token;
    bool rejected = false;
    try { clipboard.receive(data, bytes, config); } catch (const std::runtime_error&) { rejected = true; }
    WD_TEST_CHECK(rejected);
}

int main() {
    SDL_SetMainReady();
    WD_TEST_CHECK(SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE));
    WD_TEST_CHECK(SDL_Init(0));
    Profile p{};
    WD_TEST_CHECK(p.valid() && !p.clipboard && p.audio == AudioMode::Auto);
    p.fps = WD_MAX_SESSION_FPS + 1;
    WD_TEST_CHECK(!p.valid());
    checkPlayback();
    checkSelection();
    SDL_Quit();
    return 0;
}
