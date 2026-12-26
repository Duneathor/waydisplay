#pragma once
#include <array>
#include <cstdint>

namespace waydisplay {

// Match only the first successful presentation carrying a known input ID.
// Clock values are local. Never subtract a remote timestamp or guess which
// input belongs to an untagged frame.
class InputLatency {
    struct Stamp { uint64_t id, offered; };
    std::array<Stamp, 4096> samples{};

  public:
    void offer(uint64_t id, uint64_t now) { samples[id % samples.size()] = {id, now}; }
    bool present(uint64_t id, uint64_t now, uint64_t& elapsed) {
        auto& s = samples[id % samples.size()];
        if (!id || s.id != id || now < s.offered) return false;
        elapsed = now - s.offered;
        s = {};
        return true;
    }
};
} // namespace waydisplay
