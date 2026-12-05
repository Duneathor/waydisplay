// Offline AEAD benchmark. Not a production packet codec or TLS implementation.
#include "waydisplay/wd_protocol.h"
#include "wd_security_backend.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/provider.h>
#include <openssl/rand.h>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <sched.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Byte = unsigned char;
using Nonce = std::array<Byte, WD_SECURITY_UDP_NONCE_BYTES>;
using Tag = std::array<Byte, WD_SECURITY_UDP_TAG_BYTES>;
using Key = std::array<Byte, WD_SECURITY_UDP_KEY_BYTES>;
using Context = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
using Backend = std::unique_ptr<wd_security_backend, decltype(&wd_security_backend_destroy)>;

enum class Mode { seal, open, roundtrip, reject };
enum class Cipher { aes, chacha };
struct Options {
    std::vector<Cipher> ciphers{Cipher::aes, Cipher::chacha};
    std::vector<Mode> modes{Mode::seal, Mode::open, Mode::roundtrip, Mode::reject};
    std::vector<unsigned> workers{WD_SECURITY_BENCH_DEFAULT_WORKERS};
    std::vector<bool> rotating{true};
    unsigned size = 0; // all representative sizes
    unsigned packets = WD_SECURITY_BENCH_DEFAULT_PACKETS;
    unsigned repeat = WD_SECURITY_BENCH_DEFAULT_REPEATS;
    bool self_test = false;
};
constexpr std::array<unsigned, 7> packet_sizes{64, 128, 256, 512, 1024, 1400, 8900};
constexpr unsigned tls_inner_max = 16385; // 16 KiB content + TLS inner content type

const char* name(Cipher cipher) { return cipher == Cipher::aes ? "aes-256-gcm" : "chacha20-poly1305"; }
const char* name(Mode mode) {
    switch (mode) {
    case Mode::seal: return "seal";
    case Mode::open: return "open";
    case Mode::roundtrip: return "roundtrip";
    case Mode::reject: return "reject";
    }
    return "unknown";
}
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
unsigned number(std::string_view text, unsigned low, unsigned high) {
    unsigned value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < low || value > high)
        throw std::runtime_error("invalid numeric option");
    return value;
}
void usage() {
    std::cout << "waydisplay_bench_aead [--cipher aes|chacha|all] [--mode seal|open|roundtrip|reject|all]\n"
              << "  [--size all|BYTES] [--workers 1|2|4|8|all] [--cache hot|rotating|both]\n"
              << "  [--packets N] [--repeat N] [--self-test]\n"
              << "CSV measurements on stdout; environment metadata on stderr.\n";
}
Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view opt(argv[i]);
        if (opt == "--self-test") { o.self_test = true; continue; }
        require(i + 1 < argc, "missing option value");
        const std::string_view val(argv[++i]);
        if (opt == "--cipher") {
            if (val == "aes") o.ciphers = {Cipher::aes};
            else if (val == "chacha") o.ciphers = {Cipher::chacha};
            else if (val == "all") o.ciphers = {Cipher::aes, Cipher::chacha};
            else throw std::runtime_error("invalid cipher");
        } else if (opt == "--mode") {
            if (val == "seal") o.modes = {Mode::seal};
            else if (val == "open") o.modes = {Mode::open};
            else if (val == "roundtrip") o.modes = {Mode::roundtrip};
            else if (val == "reject") o.modes = {Mode::reject};
            else if (val == "all") o.modes = {Mode::seal, Mode::open, Mode::roundtrip, Mode::reject};
            else throw std::runtime_error("invalid mode");
        } else if (opt == "--size") {
            o.size = val == "all" ? 0 : number(val, 1, tls_inner_max);
        } else if (opt == "--workers") {
            if (val == "all") {
                o.workers.clear();
                for (unsigned n = 1; n <= WD_SECURITY_BENCH_MAX_WORKERS; n *= 2) o.workers.push_back(n);
            }
            else {
                const unsigned n = number(val, 1, WD_SECURITY_BENCH_MAX_WORKERS);
                require(n == 1 || n == 2 || n == 4 || n == 8, "workers must be 1, 2, 4 or 8");
                o.workers = {n};
            }
        } else if (opt == "--cache") {
            if (val == "hot") o.rotating = {false};
            else if (val == "rotating") o.rotating = {true};
            else if (val == "both") o.rotating = {false, true};
            else throw std::runtime_error("invalid cache mode");
        } else if (opt == "--packets") o.packets = number(val, 1, WD_SECURITY_BENCH_MAX_PACKETS);
        else if (opt == "--repeat") o.repeat = number(val, 1, WD_SECURITY_BENCH_MAX_REPEATS);
        else throw std::runtime_error("unknown option");
    }
    return o;
}

struct Record {
    std::array<Byte, WD_SECURITY_UDP_HEADER_WIRE_SIZE> aad{};
    Nonce nonce{};
    Tag tag{};
};
// Match the v1 UDP header and nonce byte ordering. For ChaCha, model only
// TLS 1.3 record AEAD (5-byte AAD, big-endian sequence XOR IV); libssl record
// assembly, key updates and socket I/O are deliberately not measured here.
void record_header(Record& r, Cipher cipher, unsigned size, const Nonce& iv, uint64_t seq) {
    r.nonce = iv;
    if (cipher == Cipher::aes) {
        wd_security_udp_header_wire header{};
        header.magic[0] = static_cast<Byte>(WD_SECURITY_UDP_MAGIC & 0xffu);
        header.magic[1] = static_cast<Byte>(WD_SECURITY_UDP_MAGIC >> 8);
        header.version = WD_SECURITY_PROTOCOL_VERSION;
        header.packet_class = WD_SECURITY_UDP_TILE;
        // Epoch zero; one freshly generated key per worker/case.
        for (unsigned i = 0; i < 8; ++i) {
            const auto byte = static_cast<Byte>(seq >> (i * 8));
            header.packet_number_le[i] = byte;
            r.nonce[4 + i] ^= byte;
        }
        std::memcpy(r.aad.data(), &header, sizeof(header));
    } else {
        const unsigned length = size + WD_SECURITY_UDP_TAG_BYTES;
        r.aad[0] = 23; r.aad[1] = 3; r.aad[2] = 3;
        r.aad[3] = static_cast<Byte>(length >> 8);
        r.aad[4] = static_cast<Byte>(length);
        for (unsigned i = 0; i < 8; ++i) r.nonce[11 - i] ^= static_cast<Byte>(seq >> (i * 8));
    }
}
int aad_size(Cipher cipher) { return cipher == Cipher::aes ? WD_SECURITY_UDP_HEADER_WIRE_SIZE : 5; }

struct Crypto {
    Context enc{EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free};
    Context dec{EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free};
    Nonce iv{};
    explicit Crypto(const EVP_CIPHER* algorithm) {
        Key key{};
        const bool ok = enc && dec && RAND_bytes(key.data(), key.size()) == 1 &&
                        RAND_bytes(iv.data(), iv.size()) == 1 &&
                        initialize(algorithm, key);
        OPENSSL_cleanse(key.data(), key.size());
        require(ok, "cipher initialization failed");
    }
    // Public, deterministic test-vector inputs only; benchmark keys use RAND_bytes.
    Crypto(const EVP_CIPHER* algorithm, const Key& key, const Nonce& nonce) : iv(nonce) {
        require(enc && dec && initialize(algorithm, key), "test cipher initialization failed");
    }
    bool initialize(const EVP_CIPHER* algorithm, const Key& key) {
        return EVP_EncryptInit_ex2(enc.get(), algorithm, key.data(), iv.data(), nullptr) == 1 &&
               EVP_DecryptInit_ex2(dec.get(), algorithm, key.data(), iv.data(), nullptr) == 1;
    }
    bool seal(Record& r, Cipher cipher, const Byte* in, Byte* out, int size) {
        int n = 0, tail = 0;
        return EVP_EncryptInit_ex2(enc.get(), nullptr, nullptr, r.nonce.data(), nullptr) == 1 &&
               EVP_EncryptUpdate(enc.get(), nullptr, &n, r.aad.data(), aad_size(cipher)) == 1 &&
               EVP_EncryptUpdate(enc.get(), out, &n, in, size) == 1 && n == size &&
               EVP_EncryptFinal_ex(enc.get(), out + n, &tail) == 1 && tail == 0 &&
               EVP_CIPHER_CTX_ctrl(enc.get(), EVP_CTRL_AEAD_GET_TAG, r.tag.size(), r.tag.data()) == 1;
    }
    // 1 authenticated, 0 bad tag, -1 API/setup failure. Unverified staging
    // is never published; erase it on any error before returning.
    int open(Record& r, Cipher cipher, const Byte* in, Byte* out, int size) {
        int n = 0, tail = 0;
        int result = -1;
        if (EVP_DecryptInit_ex2(dec.get(), nullptr, nullptr, r.nonce.data(), nullptr) == 1 &&
            EVP_DecryptUpdate(dec.get(), nullptr, &n, r.aad.data(), aad_size(cipher)) == 1 &&
            EVP_DecryptUpdate(dec.get(), out, &n, in, size) == 1 && n == size &&
            EVP_CIPHER_CTX_ctrl(dec.get(), EVP_CTRL_AEAD_SET_TAG, r.tag.size(), r.tag.data()) == 1) {
            if (EVP_DecryptFinal_ex(dec.get(), out + n, &tail) != 1) result = 0;
            else if (tail == 0) result = 1;
        }
        if (result != 1) OPENSSL_cleanse(out, static_cast<size_t>(size));
        return result;
    }
};

// Optional per-thread user-mode hardware cycles. Never substitute TSC ticks
// or a guessed CPU frequency when perf_event_open is restricted.
struct Cycles {
    int fd = -1;
    Cycles() {
        perf_event_attr attr{};
        attr.type = PERF_TYPE_HARDWARE; attr.size = sizeof(attr);
        attr.config = PERF_COUNT_HW_CPU_CYCLES;
        attr.disabled = 1; attr.exclude_kernel = 1; attr.exclude_hv = 1;
        attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        fd = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
    }
    ~Cycles() { if (fd >= 0) close(fd); }
    bool start() const { return fd >= 0 && ioctl(fd, PERF_EVENT_IOC_RESET, 0) == 0 && ioctl(fd, PERF_EVENT_IOC_ENABLE, 0) == 0; }
    double stop(bool started) const {
        if (!started || ioctl(fd, PERF_EVENT_IOC_DISABLE, 0) != 0) return -1;
        uint64_t data[3]{};
        if (read(fd, data, sizeof(data)) != static_cast<ssize_t>(sizeof(data)) || !data[2]) return -1;
        return static_cast<double>(data[0]) * static_cast<double>(data[1]) / static_cast<double>(data[2]);
    }
};
uint64_t cpu_ns() {
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0) return 0;
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}

struct Worker {
    Crypto crypto;
    Cipher cipher;
    Mode mode;
    unsigned size;
    size_t slots;
    size_t stride;
    std::vector<Record> records;
    std::vector<Byte> plain, encrypted, output;
    std::vector<double> samples;
    uint64_t seq = 0;
    double cycles = -1;
    uint64_t cpu = 0;
    Clock::time_point end{};
    bool ok = true;
    Worker(const EVP_CIPHER* algorithm, Cipher c, Mode m, unsigned bytes, bool rotating, unsigned packets)
        : crypto(algorithm), cipher(c), mode(m), size(bytes),
          slots(rotating ? std::max<size_t>(1, std::min<size_t>(packets, WD_SECURITY_BENCH_WORKING_SET_BYTES /
                (3 * (bytes + EVP_MAX_BLOCK_LENGTH) + sizeof(Record)))) : 1),
          stride(bytes + EVP_MAX_BLOCK_LENGTH), records(slots), plain(slots * stride),
          encrypted(slots * stride), output(slots * stride) {
        samples.reserve((packets - 1) / WD_SECURITY_BENCH_SAMPLE_INTERVAL + 1);
        for (size_t i = 0; i < slots; ++i) {
            auto* p = plain.data() + i * stride;
            for (unsigned j = 0; j < size; ++j) p[j] = static_cast<Byte>(i * 131u + j * 17u);
            if (cipher == Cipher::chacha) p[size - 1] = 23;
            if (mode == Mode::open || mode == Mode::reject) {
                record_header(records[i], cipher, size, crypto.iv, seq++);
                require(crypto.seal(records[i], cipher, p, encrypted.data() + i * stride, static_cast<int>(size)), "dataset seal failed");
                if (mode == Mode::reject) records[i].tag[0] ^= 1;
            }
        }
    }
    bool operation(size_t i) {
        const size_t slot = i % slots;
        auto& r = records[slot];
        auto* p = plain.data() + slot * stride;
        auto* e = encrypted.data() + slot * stride;
        auto* out = output.data() + slot * stride;
        if (mode == Mode::seal || mode == Mode::roundtrip) {
            record_header(r, cipher, size, crypto.iv, seq++);
            if (!crypto.seal(r, cipher, p, e, static_cast<int>(size))) return false;
        }
        if (mode != Mode::seal) {
            const int opened = crypto.open(r, cipher, e, out, static_cast<int>(size));
            return opened == (mode == Mode::reject ? 0 : 1);
        }
        return true;
    }
    bool verify(size_t last) {
        const size_t slot = last % slots;
        auto* out = output.data() + slot * stride;
        if (mode == Mode::seal && crypto.open(records[slot], cipher, encrypted.data() + slot * stride, out, static_cast<int>(size)) != 1) return false;
        if (mode == Mode::reject) return std::all_of(out, out + size, [](Byte b) { return b == 0; });
        return std::equal(out, out + size, plain.data() + slot * stride);
    }
    void run(unsigned packets, std::atomic<unsigned>& ready, std::atomic<bool>& go) {
        for (unsigned i = 0; i < WD_SECURITY_BENCH_WARMUP_PACKETS; ++i) {
            if (!operation(i)) { ok = false; break; }
        }
        Cycles counter;
        ready.fetch_add(1, std::memory_order_release);
        go.wait(false, std::memory_order_acquire);
        const auto cpu_start = cpu_ns();
        const bool counted = counter.start();
        for (unsigned i = 0; ok && i < packets; ++i) {
            if (i % WD_SECURITY_BENCH_SAMPLE_INTERVAL == 0) {
                const auto start = Clock::now();
                ok = operation(i);
                samples.push_back(std::chrono::duration<double, std::nano>(Clock::now() - start).count());
            } else ok = operation(i);
        }
        end = Clock::now();
        cycles = counter.stop(counted);
        const auto cpu_end = cpu_ns();
        cpu = cpu_start && cpu_end >= cpu_start ? cpu_end - cpu_start : 0;
        if (ok) ok = verify(packets - 1);
    }
};

double percentile(const std::vector<double>& sorted, unsigned p) {
    return sorted[(sorted.size() * p + 99) / 100 - 1];
}
const EVP_CIPHER* algorithm(const wd_security_backend& b, Cipher cipher) {
    return cipher == Cipher::aes ? b.aes256_gcm : b.chacha20_poly1305;
}
void run_case(const wd_security_backend& backend, Cipher cipher, Mode mode, unsigned size,
              unsigned count, bool rotating, unsigned packets, unsigned repeat) {
    // Keep each isolated benchmark key within the v1 UDP ceilings, including
    // warm-up and dataset construction; invalid-tag iterations are bounded too.
    // Dataset setup can encrypt at most `packets` additional records; for
    // roundtrip count both seal and open. This is deliberately conservative.
    const uint64_t operations = static_cast<uint64_t>(packets) + WD_SECURITY_BENCH_WARMUP_PACKETS;
    const uint64_t total_operations = mode == Mode::seal ? operations + 1 : operations * 2;
    const uint64_t blocks = (size + 15u) / 16u + 2u; // AAD + GCM length block
    require(total_operations <= WD_SECURITY_UDP_REKEY_HARD_PACKETS &&
            total_operations * size <= WD_SECURITY_UDP_REKEY_HARD_BYTES &&
            total_operations * blocks <= WD_SECURITY_UDP_REKEY_HARD_BLOCKS &&
            (mode != Mode::reject || operations <= WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS), "benchmark key budget exceeded");
    std::vector<std::unique_ptr<Worker>> workers;
    for (unsigned i = 0; i < count; ++i) workers.push_back(std::make_unique<Worker>(algorithm(backend, cipher), cipher, mode, size, rotating, packets));
    std::atomic<unsigned> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(count);
    try {
        for (auto& w : workers) threads.emplace_back(&Worker::run, w.get(), packets, std::ref(ready), std::ref(go));
    } catch (...) {
        go.store(true, std::memory_order_release); go.notify_all();
        for (auto& t : threads) t.join();
        throw;
    }
    while (ready.load(std::memory_order_acquire) != count) std::this_thread::yield();
    const auto start = Clock::now();
    go.store(true, std::memory_order_release); go.notify_all();
    for (auto& t : threads) t.join();
    auto end = start;
    double cycles = 0;
    uint64_t cpu = 0;
    bool have_cycles = true, have_cpu = true;
    std::vector<double> samples;
    for (auto& w : workers) {
        require(w->ok, "AEAD operation or verification failed");
        end = std::max(end, w->end);
        have_cycles = have_cycles && w->cycles >= 0;
        have_cpu = have_cpu && w->cpu != 0;
        cycles += w->cycles; cpu += w->cpu;
        samples.insert(samples.end(), w->samples.begin(), w->samples.end());
    }
    std::sort(samples.begin(), samples.end());
    const double seconds = std::chrono::duration<double>(end - start).count();
    require(seconds > 0, "invalid elapsed time");
    const double records = static_cast<double>(packets) * count;
    const unsigned overhead = cipher == Cipher::aes ? WD_SECURITY_UDP_OVERHEAD_BYTES : 5u + WD_SECURITY_UDP_TAG_BYTES;
    const double inner_bytes = records * size;
    const double useful_bytes = mode == Mode::reject ? 0 : records * (size - (cipher == Cipher::chacha ? 1u : 0u));
    const double wire_bytes = records * (size + overhead);
    std::cout << name(cipher) << ',' << name(mode) << ',' << (rotating ? "rotating" : "hot") << ','
              << count << ',' << size << ',' << workers.front()->slots << ',' << repeat << ',' << static_cast<uint64_t>(records) << ','
              << seconds << ',' << records / seconds << ',' << useful_bytes * 8 / seconds / 1e9 << ','
              << wire_bytes * 8 / seconds / 1e9 << ',' << samples.size() << ','
              << percentile(samples, 50) << ',' << percentile(samples, 95) << ',' << percentile(samples, 99) << ',';
    if (have_cpu) std::cout << static_cast<double>(cpu) / records << ',' << static_cast<double>(cpu) / 1e9 / seconds;
    else std::cout << "NA,NA";
    std::cout << ',';
    if (have_cycles) std::cout << cycles / records << ',' << cycles / inner_bytes;
    else std::cout << "NA,NA";
    std::cout << '\n';
}

void known_answer(const wd_security_backend& backend) {
    // docs/security/vectors.md, main challenge (public synthetic key).
    const Key key{0x8c, 0x94, 0x90, 0x9d, 0xc7, 0xcd, 0x34, 0x53, 0xca, 0xf9, 0xa0, 0x61, 0xdb, 0xef, 0x0d, 0x21, 0x53, 0x1d, 0x8e, 0xbe, 0xbb, 0xe7, 0x70, 0x84, 0x70, 0xbb, 0x2e, 0x56, 0x4b, 0xe3, 0xc1, 0x2e};
    const Nonce iv{0x3c, 0x90, 0xcd, 0x66, 0x03, 0x90, 0xea, 0x72, 0x23, 0xc1, 0x3e, 0x00};
    const Tag expected_tag{0x4a, 0xbb, 0x26, 0x25, 0xe1, 0xc1, 0x88, 0xbf, 0x20, 0x93, 0xaf, 0x68, 0x40, 0xab, 0xf0, 0x08};
    const std::array<Byte, 16> expected_cipher{0x18, 0x97, 0x54, 0x03, 0x2f, 0xc8, 0x23, 0xdc, 0x81, 0x06, 0xb7, 0x2a, 0x66, 0xd7, 0x5a, 0x19};
    const std::array<Byte, 16> expected_aad{0x57, 0x44, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    std::array<Byte, 16 + EVP_MAX_BLOCK_LENGTH> plain{}, ciphertext{}, opened{};
    for (unsigned i = 0; i < 16; ++i) plain[i] = static_cast<Byte>(i);
    Crypto crypto(backend.aes256_gcm, key, iv);
    Record r{};
    record_header(r, Cipher::aes, 16, iv, 0);
    r.aad[offsetof(wd_security_udp_header_wire, packet_class)] = WD_SECURITY_UDP_MAIN_CHALLENGE;
    require(r.aad == expected_aad && r.nonce == iv, "known-answer header mismatch");
    require(crypto.seal(r, Cipher::aes, plain.data(), ciphertext.data(), 16) &&
            r.tag == expected_tag && std::equal(expected_cipher.begin(), expected_cipher.end(), ciphertext.begin()),
            "known-answer AES-GCM seal mismatch");
    require(crypto.open(r, Cipher::aes, ciphertext.data(), opened.data(), 16) == 1 &&
            std::equal(plain.begin(), plain.begin() + 16, opened.begin()), "known-answer AES-GCM open mismatch");
}

void self_test(const wd_security_backend& backend) {
    known_answer(backend);
    for (Cipher cipher : {Cipher::aes, Cipher::chacha}) {
        Crypto crypto(algorithm(backend, cipher));
        std::array<Byte, 64 + EVP_MAX_BLOCK_LENGTH> plain{}, ciphertext{}, out{};
        Record r{}, second{};
        record_header(r, cipher, 64, crypto.iv, 0);
        record_header(second, cipher, 64, crypto.iv, 1);
        require(r.nonce != second.nonce, "nonce encoding collision");
        require(crypto.seal(r, cipher, plain.data(), ciphertext.data(), 64), "self-test seal failed");
        require(crypto.open(r, cipher, ciphertext.data(), out.data(), 64) == 1 && std::equal(plain.begin(), plain.begin() + 64, out.begin()), "self-test open failed");
        for (Byte* damaged : {&r.tag[0], &r.aad[0], &ciphertext[0]}) {
            *damaged ^= 1;
            std::fill(out.begin(), out.end(), 0xff);
            require(crypto.open(r, cipher, ciphertext.data(), out.data(), 64) == 0 && std::all_of(out.begin(), out.begin() + 64, [](Byte b) { return b == 0; }), "tamper accepted or staging not cleared");
            *damaged ^= 1;
        }
        require(crypto.seal(second, cipher, plain.data(), ciphertext.data(), 64) && crypto.open(second, cipher, ciphertext.data(), out.data(), 64) == 1, "context reuse failed");
        for (Mode mode : {Mode::seal, Mode::open, Mode::roundtrip, Mode::reject}) {
            run_case(backend, cipher, mode, 64, 2, true, 16, 1);
            run_case(backend, cipher, mode, cipher == Cipher::aes ? 8900 : tls_inner_max, 1, false, 16, 1);
        }
    }
}
void metadata(const wd_security_backend& backend) {
    std::cerr << "OpenSSL: " << OpenSSL_version(OPENSSL_VERSION) << "\ncompiler: " << __VERSION__ << '\n';
#ifdef WD_SECURITY_BENCH_BUILD_TYPE
    std::cerr << "CMake build type: " << WD_SECURITY_BENCH_BUILD_TYPE << '\n';
#endif
    std::cerr << "OpenSSL build: " << OpenSSL_version(OPENSSL_CFLAGS) << '\n';
    for (Cipher c : {Cipher::aes, Cipher::chacha}) {
        const auto* provider = EVP_CIPHER_get0_provider(algorithm(backend, c));
        std::cerr << name(c) << " provider: " << (provider ? OSSL_PROVIDER_get0_name(provider) : "unknown") << '\n';
    }
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::string line;
    bool model = false, flags = false;
    while (std::getline(cpuinfo, line) && (!model || !flags)) {
        if (!model && line.starts_with("model name")) { std::cerr << line << '\n'; model = true; }
        if (!flags && line.starts_with("flags")) { std::cerr << line << '\n'; flags = true; }
    }
    cpu_set_t mask;
    if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
        std::cerr << "allowed CPUs:";
        for (int i = 0; i < CPU_SETSIZE; ++i) if (CPU_ISSET(i, &mask)) std::cerr << ' ' << i;
        std::cerr << '\n';
        for (int i = 0; i < CPU_SETSIZE; ++i) if (CPU_ISSET(i, &mask)) {
            std::ifstream governor("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/scaling_governor");
            if (governor >> line) std::cerr << "CPU " << i << " governor: " << line << '\n';
        }
    }
    std::cerr << "warmup=" << WD_SECURITY_BENCH_WARMUP_PACKETS << " sample_interval=" << WD_SECURITY_BENCH_SAMPLE_INTERVAL
              << " rotating_bytes_per_worker=" << WD_SECURITY_BENCH_WORKING_SET_BYTES << '\n';
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") { usage(); return 0; }
        const auto options = parse(argc, argv);
        wd_security_backend* raw = nullptr;
        const auto result = wd_security_backend_create(&raw);
        require(result == WD_SECURITY_BACKEND_OK, wd_security_backend_result_string(result));
        const Backend backend(raw, wd_security_backend_destroy);
        metadata(*backend);
        std::cout << std::fixed << std::setprecision(6)
                  << "cipher,mode,cache,workers,inner_bytes,slots_per_worker,repeat,records,wall_s,records_s,useful_gbps,record_gbps,latency_samples,p50_ns,p95_ns,p99_ns,cpu_ns_record,cpu_cores,cycles_record,cycles_inner_byte\n";
        if (options.self_test) { self_test(*backend); return 0; }
        for (const auto cipher : options.ciphers) {
            std::vector<unsigned> sizes;
            if (options.size) sizes.push_back(options.size);
            else {
                sizes.assign(packet_sizes.begin(), packet_sizes.end());
                if (cipher == Cipher::chacha) sizes.push_back(tls_inner_max);
            }
            for (const auto size : sizes) for (const auto mode : options.modes)
                for (const bool rotating : options.rotating) for (const auto workers : options.workers)
                    for (unsigned repeat = 1; repeat <= options.repeat; ++repeat)
                        run_case(*backend, cipher, mode, size, workers, rotating, options.packets, repeat);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "benchmark failed: " << e.what() << '\n';
        return 1;
    }
}
