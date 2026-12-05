#pragma once
#include "waydisplay/wd_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

enum wd_tile_fragment_validation {
    WD_TILE_FRAGMENT_VALID,
    WD_TILE_FRAGMENT_IDENTITY,
    WD_TILE_FRAGMENT_GEOMETRY,
    WD_TILE_FRAGMENT_LAYOUT,
};
/* Shared serialized fragment contract. Caller first decodes the header;
 * session content-epoch and generation admission remain separate policies. */
enum wd_tile_fragment_validation wd_tile_fragment_validate(const struct wd_udp_tile_packet_decoded* header, size_t packet_size,
                                                           uint16_t payload_target, const struct wd_server_config_payload* config);

#ifdef __cplusplus
}
#endif
