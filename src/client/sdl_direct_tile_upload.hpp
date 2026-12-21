#pragma once

#include "present_telemetry.hpp"
#include "render_planning.hpp"
#include "stream_ownership.h"
#include "tile_present_queue.hpp"

#include <vector>

struct SDL_Texture;

namespace waydisplay {

struct ClientState;

enum class TileUploadPath { Direct, Staged, Failed };

// Reuse the renderer's storage across frames. The ownership fence, generations
// and input metadata belong to the same drain as the pixels.
struct ClientTilePresentation {
    wd_client_content_ownership_snapshot ownership{};
    ClientPresentTelemetryBatch telemetry;
    bool includes_repair = false;
    std::vector<ClientTileUpload> uploads;
    std::vector<ClientDirtyRect> dirty_rects;
    std::vector<ClientDirtyRect> direct_rects;
    std::vector<uint16_t> tile_ids;
    std::vector<ClientTileGenerationUpdate> generations;

    void claim(ClientState& state, bool full);
    TileUploadPath prepare_uploads(ClientState& state, bool full, const ClientTextureUploadCostModel& costs);
    void finish(ClientState& state, bool presented);
};

bool upload_completed_tiles_direct(ClientState& state, SDL_Texture* texture, std::vector<ClientTileUpload>& uploads,
                                   std::vector<ClientDirtyRect>& uploaded_rects);
void recycle_direct_tile_upload_buffers(ClientState& state, std::vector<ClientTileUpload>& uploads);

} // namespace waydisplay
