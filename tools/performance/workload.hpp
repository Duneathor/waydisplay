#pragma once
#include "waydisplay/wd_config.h"
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace wd::perf {
// Canonical byte streams, independent of host endianness and libc PRNGs.
// Visual is RGBA8, audio is signed 16-bit LE PCM, input is synthetic events.
enum class Kind { visual, audio, input, probe };
inline void fill(Kind kind, uint32_t seed, uint64_t index, std::span<uint8_t> out) {
    uint32_t state = seed ^ static_cast<uint32_t>(index) ^
        static_cast<uint32_t>(index >> 32) ^ (0x9e3779b9u * (1u + static_cast<uint32_t>(kind)));
    for (size_t i = 0; i < out.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        switch (kind) {
        case Kind::visual: out[i] = i % 4 == 3 ? 255 : static_cast<uint8_t>((i / 4 + index) ^ (state >> 28)); break;
        case Kind::audio: {
            const uint16_t sample = static_cast<uint16_t>(((i / 2 + index) % 256) * 256u);
            out[i] = static_cast<uint8_t>(sample >> (8 * (i % 2))); break;
        }
        case Kind::input: out[i] = static_cast<uint8_t>((index >> (8 * (i % 8))) ^ (i / 8)); break;
        case Kind::probe: out[i] = static_cast<uint8_t>(state >> 24); break;
        }
    }
}
inline uint64_t hash(std::span<const uint8_t> bytes) {
    uint64_t value = 14695981039346656037ull;
    for (auto b : bytes) { value ^= b; value *= 1099511628211ull; }
    return value;
}
struct Histogram {
    std::array<uint64_t, WD_PERF_LATENCY_BUCKETS> bins{};
    uint64_t count{}, overflow{}, maximum{};
    void add(uint64_t ns) {
        ++count;
        if (ns > maximum) maximum = ns;
        const auto bucket = ns / WD_PERF_LATENCY_BUCKET_NS;
        if (bucket >= bins.size()) ++overflow;
        else ++bins[bucket];
    }
    // Nearest rank; return inclusive bucket upper bound, or observed maximum
    // for an overflow percentile. Callers disclose overflow and resolution.
    uint64_t percentile(unsigned permille) const {
        if (!count || !permille || permille > 1000) throw std::invalid_argument("percentile");
        const uint64_t rank = (count / 1000) * permille + ((count % 1000) * permille + 999) / 1000;
        uint64_t cumulative = 0;
        for (size_t i = 0; i < bins.size(); ++i) {
            cumulative += bins[i];
            if (cumulative >= rank) return (i + 1) * WD_PERF_LATENCY_BUCKET_NS - 1;
        }
        return maximum;
    }
};
}
