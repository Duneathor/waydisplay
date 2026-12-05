#include "workload.hpp"
#include "waydisplay/wd_time.h"
#include <charconv>
#include <iostream>
#include <string_view>
#include <vector>

using namespace wd::perf;
static unsigned number(std::string_view s, unsigned max) {
    unsigned n{};
    const auto r = std::from_chars(s.data(), s.data()+s.size(), n);
    if (r.ec != std::errc{} || r.ptr != s.data()+s.size() || n > max) throw std::invalid_argument("invalid numeric option");
    return n;
}
static void check(bool ok) { if (!ok) throw std::runtime_error("self-test failure"); }
static void self_test() {
    std::array<uint8_t, 64> a{}, b{};
    constexpr std::array<uint64_t, 4> expected{11590485624633759087ull, 163346869016903525ull,
                                               2445097930343169477ull, 648057924933320717ull};
    for (auto kind : {Kind::visual, Kind::audio, Kind::input, Kind::probe}) {
        fill(kind, WD_PERF_WORKLOAD_SEED, 42, a); fill(kind, WD_PERF_WORKLOAD_SEED, 42, b);
        check(a == b); fill(kind, WD_PERF_WORKLOAD_SEED, 43, b); check(a != b);
        if (WD_PERF_WORKLOAD_SEED == 0x57445045u) check(hash(a) == expected[static_cast<unsigned>(kind)]);
        std::cout << static_cast<unsigned>(kind) << ',' << hash(a) << '\n';
    }
    Histogram h; h.add(0); h.add(1000); h.add(2000); h.add(9000000);
    check(h.count == 4 && h.overflow == 1 && h.percentile(500) == 1999 && h.percentile(999) == 9000000);
    const auto before = wd_now_ns(); check(before <= wd_now_ns());
}
struct Result { uint64_t elapsed{}, operations{}, bytes{}, checksum{}; Histogram latency; };
static Result phase(unsigned seconds, bool sample, Kind kind, std::span<uint8_t> buf) {
    Result r;
    const auto start = wd_now_ns();
    const auto duration = seconds * WD_NSEC_PER_SEC;
    uint64_t now = start;
    while (now - start < duration) {
        const bool timed = sample && r.operations % WD_PERF_SAMPLE_INTERVAL == 0;
        const auto before = timed ? wd_now_ns() : 0;
        fill(kind, WD_PERF_WORKLOAD_SEED, r.operations, buf);
        r.checksum ^= hash(buf);
        if (timed) r.latency.add(wd_now_ns() - before);
        ++r.operations; r.bytes += buf.size();
        now = wd_now_ns();
    }
    r.elapsed = now - start;
    return r;
}
int main(int argc, char **argv) try {
    unsigned warmup = WD_PERF_WARMUP_SECONDS, duration = WD_PERF_MEASURE_SECONDS, repeats = WD_PERF_REPEATS;
    if (argc == 2 && std::string_view(argv[1]) == "--self-test") { self_test(); return 0; }
    if (argc == 2 && std::string_view(argv[1]) == "--defaults") {
        std::cout << "{\"warmup\":" << warmup << ",\"duration\":" << duration << ",\"repeats\":" << repeats
                  << ",\"media_seconds\":" << WD_PERF_MEDIA_SECONDS << ",\"soak_seconds\":" << WD_PERF_SOAK_SECONDS << "}\n";
        return 0;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (++i == argc) throw std::invalid_argument("missing option value");
        if (arg == "--warmup") warmup = number(argv[i], WD_PERF_MAX_SECONDS);
        else if (arg == "--duration") duration = number(argv[i], WD_PERF_MAX_SECONDS);
        else if (arg == "--repeats") repeats = number(argv[i], WD_PERF_MAX_REPEATS);
        else throw std::invalid_argument("unknown option");
    }
    if (!duration || !repeats) throw std::invalid_argument("duration and repeats must be positive");
    std::cout << "schema,workload,repeat,instrumented,elapsed_ns,operations,payload_bytes,checksum,samples,overflow,p50_ns,p95_ns,p99_ns,p999_ns,max_ns,offered,admitted,kernel_completed,peer_validated,presented\n";
    std::vector<uint8_t> buf(1168);
    for (unsigned i = 0; i < repeats; ++i) for (unsigned j = 0; j < 2; ++j) {
        const bool sampled = (i + j) % 2 != 0;
        phase(warmup, sampled, Kind::probe, buf);
        const auto r = phase(duration, sampled, Kind::probe, buf);
        std::cout << "1,synthetic_probe_generation," << i << ',' << sampled << ',' << r.elapsed << ',' << r.operations << ',' << r.bytes << ',' << r.checksum << ',' << r.latency.count << ',' << r.latency.overflow;
        for (unsigned p : {500u, 950u, 990u, 999u}) { std::cout << ','; if (r.latency.count) std::cout << r.latency.percentile(p); }
        std::cout << ','; if (r.latency.count) std::cout << r.latency.maximum;
        std::cout << ",,,,,\n"; // no transport or presentation in this adapter
    }
    return 0;
} catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
