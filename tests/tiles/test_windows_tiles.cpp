// Host-side test of the Windows software framebuffer, independent of Win32.
#include "resize.hpp"
#include "tiles.hpp"
#include "latency.hpp"
#include "tile_render_policy.hpp"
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
    waydisplay::InputLatency latency;
    uint64_t elapsed = 0;
    latency.offer(2, 125);
    WD_TEST_CHECK(!latency.present(1, 170, elapsed));
    WD_TEST_CHECK(latency.present(2, 180, elapsed) && elapsed == 55);
    WD_TEST_CHECK(!latency.present(2, 220, elapsed));
    latency.offer(3, 270);
    latency.offer(4099, 300);
    WD_TEST_CHECK(!latency.present(3, 320, elapsed));
    WD_TEST_CHECK(waydisplay::client_remote_frame_wait_ns(100, 50, 101, 16, true) == 0);
    WD_TEST_CHECK(waydisplay::client_remote_frame_wait_ns(100, 100, 101, 16, true) == 15);
    waydisplay::Damage damage;
    damage.reset();
    damage.add({0, 0, 16, 16}, 4096);
    damage.add({16, 0, 16, 16}, 4096);
    WD_TEST_CHECK(!damage.full && damage.areas.size() == 1 && damage.areas[0].w == 32);
    damage.add({0, 16, 64, 32}, 4096);
    WD_TEST_CHECK(damage.full && damage.areas.empty());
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
    constexpr uint64_t ms = WD_NSEC_PER_MSEC;
    surface.summary(packet, sizeof(summary) + sizeof(missing), 0);
    missing.tile_generation = 5;
    std::memcpy(packet + sizeof(summary), &missing, sizeof(missing));
    surface.summary(packet, sizeof(summary) + sizeof(missing), 100 * ms);
    WD_TEST_CHECK(surface.repairs(149 * ms).empty());
    // Half the screen is missing, so the large-batch grace applies.
    WD_TEST_CHECK(surface.repairs(249 * ms).empty());
    auto repair = surface.repairs(250 * ms);
    constexpr auto headerBytes = sizeof(wd_tile_repair_request_payload_header);
    WD_TEST_CHECK(repair.size() == headerBytes + sizeof(wd_tile_repair_entry));
    wd_tile_repair_entry entry{};
    std::memcpy(&entry, repair.data() + headerBytes, sizeof(entry));
    WD_TEST_CHECK(entry.tile_id == 1 && entry.requested_generation == 5);
    WD_TEST_CHECK(surface.repairs(499 * ms).empty());
    WD_TEST_CHECK(surface.repairs(500 * ms) == repair);
    WD_TEST_CHECK(surface.repairs(999 * ms).empty());
    WD_TEST_CHECK(surface.repairs(1000 * ms) == repair);
    h.connection_token = 1;
    h.tile_generation = 5;
    WD_TEST_CHECK(wd_zstd_compress(raw, sizeof(raw), payload, 512, 1, &size));
    WD_TEST_CHECK(send() && surface.repairReady());
    WD_TEST_CHECK(surface.repairs(2000 * ms).empty() && surface.repairReady());
    surface.presented();
    WD_TEST_CHECK(!surface.repairReady() && surface.repairs(3000 * ms).empty());
    WD_TEST_CHECK(!surface.damage.full && surface.damage.areas.empty());

    // A single fragment with no generation summary still triggers repair.
    auto partial = h;
    partial.tile_size = WD_TILE_16x16;
    partial.tile_generation = 6;
    partial.tile_payload_size = 1024;
    partial.payload_size = 512;
    partial.tile_pkt_count = 2;
    partial.flags = 0;
    WD_TEST_CHECK(wd_udp_tile_packet_encode_header(packet, sizeof(packet), &partial));
    WD_TEST_CHECK(!surface.packet(packet, sizeof(packet), 0));
    WD_TEST_CHECK(surface.repairs(249 * ms).empty());
    WD_TEST_CHECK(!surface.repairs(250 * ms).empty() && surface.timedOut == 1);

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
    c.content_epoch = h.content_epoch + 1;
    ++c.config_epoch;
    c.width = 512;
    c.tiles_x = c.total_tiles = 32;
    WD_TEST_CHECK(surface.configure(c));
    summary.content_epoch = c.content_epoch;
    summary.tile_count = c.total_tiles;
    wd_tile_generation_entry batch[32]{};
    for (uint16_t i = 0; i < 32; ++i) batch[i] = {i, 10};
    std::memcpy(packet, &summary, sizeof(summary));
    auto bytes = wd_generation_pack(packet + sizeof(summary), batch, 32);
    WD_TEST_CHECK(bytes < sizeof(batch));
    surface.summary(packet, sizeof(summary) + bytes - 1, 0);
    WD_TEST_CHECK(surface.repairs(150 * ms).empty());
    surface.summary(packet, sizeof(summary) + bytes, 0);
    WD_TEST_CHECK(surface.repairs(150 * ms).empty());
    repair = surface.repairs(250 * ms);
    WD_TEST_CHECK(repair.size() > headerBytes && repair.size() < sizeof(batch) + headerBytes);
    wd_tile_repair_entry decoded[32]{};
    WD_TEST_CHECK(wd_generation_unpack(decoded, repair.data() + headerBytes, repair.size() - headerBytes, 32));
    for (auto e : decoded) WD_TEST_CHECK(e.tile_id < 32 && e.requested_generation == 10);

    // A single missing tile on a normal grid uses the short grace, even
    // when a second delta supersedes its generation before the deadline.
    ++c.content_epoch;
    ++c.config_epoch;
    WD_TEST_CHECK(surface.configure(c));
    surface.presented();
    summary.content_epoch = c.content_epoch;
    summary.tile_count = 1;
    std::memcpy(packet, &summary, sizeof(summary));
    auto gap = [&](uint64_t generation, uint64_t now) {
        missing = {0, generation};
        std::memcpy(packet + sizeof(summary), &missing, sizeof(missing));
        surface.summary(packet, sizeof(summary) + sizeof(missing), now);
    };
    gap(2, 0);
    gap(3, 100 * ms);
    WD_TEST_CHECK(surface.repairs(149 * ms).empty() && !surface.repairs(150 * ms).empty());

    // Only the first fragment carries the input extension. It must survive
    // reassembly and be consumed exactly once by a successful SDL commit.
    uint8_t fragment[WD_UDP_TILE_HEADER_MAX_SIZE + 512]{};
    partial.content_epoch = c.content_epoch;
    partial.flags = WD_UDP_TILE_FLAG_INPUT_SEQUENCE;
    partial.input_sequence = 77;
    WD_TEST_CHECK(wd_udp_tile_packet_encode_header(fragment, sizeof(fragment), &partial));
    WD_TEST_CHECK(!surface.packet(fragment, sizeof(fragment), 180 * ms));
    partial.flags = 0;
    partial.input_sequence = 0;
    partial.tile_pkt_id = 1;
    WD_TEST_CHECK(wd_udp_tile_packet_encode_header(fragment, sizeof(fragment), &partial));
    WD_TEST_CHECK(surface.packet(fragment, WD_UDP_TILE_HEADER_MIN_SIZE + 512, 190 * ms));
    WD_TEST_CHECK(surface.repairReady() && surface.inputSequence == 77);
    WD_TEST_CHECK(!surface.damage.full && surface.damage.areas.size() == 1);
    surface.presented();
    WD_TEST_CHECK(!surface.repairReady() && !surface.inputSequence && surface.repairs(500 * ms).empty());
    wd_client_stats_payload stats{};
    stats.udp_interarrival_samples = WD_CLIENT_RUNTIME_GAP_MIN_SAMPLES;
    stats.udp_interarrival_max_ns = 300 * ms;
    surface.updatePressure(stats);
    gap(7, 600 * ms);
    WD_TEST_CHECK(surface.repairs(949 * ms).empty() && !surface.repairs(950 * ms).empty());
    WD_TEST_CHECK(surface.repairs(1549 * ms).empty() && !surface.repairs(1550 * ms).empty());
}
