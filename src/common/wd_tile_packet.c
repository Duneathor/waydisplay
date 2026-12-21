#include "waydisplay/wd_tile_packet.h"

#include "waydisplay/wd_branch.h"
#include "waydisplay/wd_tile.h"
#include "waydisplay/wd_zstd.h"

enum wd_tile_fragment_validation wd_tile_fragment_validate(const struct wd_udp_tile_packet_decoded* h, size_t packet_size,
                                                           uint16_t payload_target, const struct wd_server_config_payload* cfg) {
    if (WD_UNLIKELY(!h || !cfg || h->session_id != cfg->session_id || h->connection_token != cfg->connection_token))
        return WD_TILE_FRAGMENT_IDENTITY;
    uint16_t width, height;
    if (WD_UNLIKELY(!wd_tile_dimensions_for_size_code(h->tile_size, &width, &height)))
        return WD_TILE_FRAGMENT_GEOMETRY;
    const uint16_t count = wd_total_tiles_for_size_with_tile(cfg->width, cfg->height, width, height);
    if (WD_UNLIKELY(!count || h->tile_id >= count))
        return WD_TILE_FRAGMENT_GEOMETRY;
    if (WD_UNLIKELY(!h->tile_pkt_count || h->tile_pkt_id >= h->tile_pkt_count || !h->payload_size || !h->tile_payload_size))
        return WD_TILE_FRAGMENT_LAYOUT;
    const size_t raw = (size_t)width * height * WD_BYTES_PER_PIXEL;
    if (wd_udp_tile_packet_is_compressed(h) ? h->tile_payload_size > wd_zstd_compress_bound(raw) : h->tile_payload_size != raw)
        return WD_TILE_FRAGMENT_LAYOUT;
    return wd_udp_tile_fragment_layout_valid(h, packet_size, payload_target, h->tile_payload_size) ? WD_TILE_FRAGMENT_VALID
                                                                                                   : WD_TILE_FRAGMENT_LAYOUT;
}
