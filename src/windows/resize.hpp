#pragma once

#include "waydisplay/wd_protocol.h"
#include <algorithm>

namespace waydisplay {

// Track the last request independently of SERVER_CONFIG. While a resize is
// in flight the user can drag back to the still-active server resolution.
class WindowResize {
    struct Size {
        uint16_t width, height;
        bool operator==(const Size&) const = default;
    };
    Size sent, target;
    uint64_t changedAt = 0;

  public:
    explicit WindowResize(const wd_server_config_payload& config)
        : sent{config.width, config.height}, target(sent) {}

    void observe(int width, int height, uint64_t nowNs) {
        if (width <= 0 || height <= 0) {
            target = sent;
            return;
        }
        // Fit large or portrait displays inside both server limits.
        const double scale = std::min({1.0, double(WD_MAX_RENDER_WIDTH) / width,
                                      double(WD_MAX_RENDER_HEIGHT) / height});
        const Size size{uint16_t(std::max(1.0, width * scale + 0.5)),
                        uint16_t(std::max(1.0, height * scale + 0.5))};
        if (size != target) {
            target = size;
            changedAt = nowNs;
        }
    }

    bool take(uint64_t nowNs, const wd_server_config_payload& config, wd_display_resize_payload& request) {
        if (target == sent || nowNs - changedAt < WD_CLIENT_RESIZE_DEBOUNCE_NS) return false;
        sent = target;
        request = {config.session_id, config.connection_token, sent.width, sent.height};
        return true;
    }
};

} // namespace waydisplay
