// Host-side test of the Windows software framebuffer, independent of Win32.
#include "resize.hpp"
#include "tiles.hpp"
#include "../test_check.h"

static void testWindowResize() {
    constexpr uint64_t delay = WD_CLIENT_RESIZE_DEBOUNCE_NS;
    wd_server_config_payload c{};
    c.session_id = 7;
    c.connection_token = 0x1122334455667788ull;
    c.width = 800;
    c.height = 600;
    waydisplay::WindowResize resize(c);
    wd_display_resize_payload request{};
    resize.observe(800, 600, 0);
    WD_TEST_CHECK(!resize.take(delay, c, request));

    // A drag produces one request. Duplicate SDL events do not delay it.
    resize.observe(900, 700, delay);
    resize.observe(913, 709, delay + 10);
    resize.observe(913, 709, delay + 20);
    WD_TEST_CHECK(!resize.take(2 * delay + 9, c, request));
    WD_TEST_CHECK(resize.take(2 * delay + 10, c, request));
    WD_TEST_CHECK(request.width == 913 && request.height == 709);
    WD_TEST_CHECK(request.session_id == c.session_id && request.connection_token == c.connection_token);
    WD_TEST_CHECK(!resize.take(3 * delay, c, request));

    // Return to the original size before the previous request is acknowledged.
    resize.observe(800, 600, 3 * delay);
    WD_TEST_CHECK(resize.take(4 * delay, c, request));
    WD_TEST_CHECK(request.width == 800 && request.height == 600);

    // Cancel an unsent drag by returning to the last size or minimizing.
    resize.observe(900, 700, 4 * delay);
    resize.observe(800, 600, 4 * delay + 1);
    WD_TEST_CHECK(!resize.take(5 * delay + 1, c, request));
    resize.observe(900, 700, 6 * delay);
    resize.observe(0, 0, 6 * delay + 1);
    WD_TEST_CHECK(!resize.take(7 * delay + 1, c, request));

    resize.observe(7680, 4320, 8 * delay);
    WD_TEST_CHECK(resize.take(9 * delay, c, request));
    WD_TEST_CHECK(request.width == 3840 && request.height == 2160);
    resize.observe(8192, 2160, 9 * delay);
    WD_TEST_CHECK(resize.take(10 * delay, c, request));
    WD_TEST_CHECK(request.width == 4096 && request.height == 1080);
}

int main() {
    testWindowResize();
    waydisplay::Surface surface;
    wd_server_config_payload c{};
    c.session_id = 1;
    c.connection_token = c.config_epoch = c.content_epoch = 1;
    c.server_udp_port = 5001;
    c.width = 19;
    c.height = 15;
    c.tile_width = c.tile_height = 16;
    c.tiles_x = c.total_tiles = 2;
    c.tiles_y = 1;
    c.pixel_format = WD_PIXEL_FORMAT_XRGB8888;
    c.compression_mode = WD_COMPRESSION_ZSTD;
    c.zstd_level = 1;
    c.udp_payload_target = 512;
    WD_TEST_CHECK(surface.configure(c));
    wd_udp_tile_packet_decoded h{};
    h.session_id = h.connection_token = h.content_epoch = 1;
    h.tile_id = 1;
    h.tile_size = WD_TILE_16x16;
    h.tile_generation = 3;
    h.tile_pkt_count = 2;
    h.tile_pkt_id = 1;
    h.payload_size = 512;
    h.tile_payload_size = 1024;
    uint8_t packet[WD_UDP_TILE_HEADER_MIN_SIZE + 512]{};
    auto send = [&] {
        WD_TEST_CHECK(wd_udp_tile_packet_encode_header(packet, sizeof(packet), &h));
        return surface.packet(packet, WD_UDP_TILE_HEADER_MIN_SIZE + h.payload_size);
    };
    auto* payload = packet + WD_UDP_TILE_HEADER_MIN_SIZE;
    std::memset(payload, 0x34, 512);
    WD_TEST_CHECK(!send() && !send());
    h.tile_pkt_id = 0;
    WD_TEST_CHECK(send());
    WD_TEST_CHECK(surface.pixels.back() == 0x34343434);
    // An older overlapping compressed tile may only update the left base tile.
    h.tile_size = WD_TILE_32x32;
    h.tile_id = 0;
    h.tile_generation = 2;
    h.flags = WD_UDP_TILE_FLAG_COMPRESSED;
    h.tile_pkt_count = 1;
    uint8_t raw[4096];
    std::memset(raw, 0x42, sizeof(raw));
    uint32_t size = 0;
    WD_TEST_CHECK(wd_zstd_compress(raw, sizeof(raw), payload, 512, 1, &size));
    h.tile_payload_size = h.payload_size = uint16_t(size);
    WD_TEST_CHECK(send() && !send());
    WD_TEST_CHECK(surface.pixels.front() == 0x42424242 && surface.pixels.back() == 0x34343434);
    // Reject a corrupted frame and reuse the same decoder on the next packet.
    h.tile_generation = 3;
    payload[0] ^= 0xff;
    WD_TEST_CHECK(!send());
    payload[0] ^= 0xff;
    WD_TEST_CHECK(send() && surface.pixels.back() == 0x34343434);
    h.connection_token++;
    h.tile_generation++;
    WD_TEST_CHECK(!send());
    wd_tile_summary_payload_header summary{1, 1, 1, 0, 1, WD_TILE_SUMMARY_DELTA};
    wd_tile_generation_entry missing{1, 4};
    std::memcpy(packet, &summary, sizeof(summary));
    std::memcpy(packet + sizeof(summary), &missing, sizeof(missing));
    surface.summary(packet, sizeof(summary) + sizeof(missing));
    WD_TEST_CHECK(surface.repairs().size() == sizeof(wd_tile_repair_request_payload_header) + sizeof(wd_tile_repair_entry));
    // The server accepts a new resolution. Reject old packets, then paint
    // the entire resized framebuffer from a tile in the new epoch.
    c.width = 29;
    c.height = 13;
    c.content_epoch++;
    c.config_epoch++;
    WD_TEST_CHECK(surface.configure(c) && surface.repairs().empty());
    WD_TEST_CHECK(surface.pixels.size() == 29 * 13);
    WD_TEST_CHECK(wd_zstd_compress(raw, sizeof(raw), payload, 512, 1, &size));
    h.connection_token = 1;
    WD_TEST_CHECK(!send());
    h.content_epoch = c.content_epoch;
    WD_TEST_CHECK(send() && surface.pixels.back() == 0x42424242);
    // Late repairs may not overwrite a video frame or queue tile requests.
    surface.switchOwner(++h.content_epoch, true);
    ++h.tile_generation;
    WD_TEST_CHECK(!send() && surface.videoOwner);
    summary.content_epoch = h.content_epoch;
    std::memcpy(packet, &summary, sizeof(summary));
    std::memcpy(packet + sizeof(summary), &missing, sizeof(missing));
    surface.summary(packet, sizeof(summary) + sizeof(missing));
    WD_TEST_CHECK(surface.repairs().empty());
    ++h.content_epoch;
    WD_TEST_CHECK(wd_zstd_compress(raw, sizeof(raw), payload, 512, 1, &size));
    WD_TEST_CHECK(send() && !surface.videoOwner);
}
