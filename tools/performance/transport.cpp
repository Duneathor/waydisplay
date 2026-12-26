#include "workload.hpp"
#include "waydisplay/wd_time.h"
#include "waydisplay/wd_protocol_codec.h"
#include "wd_async_udp.h"
#include "wd_async_tcp.h"
#include "client_async_udp.hpp"
#include "client_async_tcp.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <iostream>
#include <memory>
#include <string_view>
#include <vector>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef WD_URING_PERF_ENABLED
#define WD_URING_PERF_ENABLED 0
#endif
using namespace waydisplay;
namespace {
struct Unavailable : std::runtime_error { using std::runtime_error::runtime_error; };
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Fd {
    int value;
    explicit Fd(int fd) : value(fd) { require(fd >= 0, "socket creation failed"); }
    ~Fd() { close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};
struct Options {
    unsigned warmup = WD_PERF_WARMUP_SECONDS, duration = WD_PERF_MEASURE_SECONDS;
    unsigned repeats = WD_PERF_REPEATS, entries = WD_PERF_TRANSPORT_RING;
    unsigned batch = WD_PERF_TRANSPORT_BATCH, payload = WD_PERF_UDP_PAYLOAD_BYTES;
    unsigned socket_bytes = WD_PERF_TRANSPORT_SOCKET_BYTES;
    std::string_view mode = "udp";
};
unsigned number(std::string_view s, unsigned max) {
    unsigned n{};
    const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    require(r.ec == std::errc{} && r.ptr == s.data() + s.size() && n <= max, "invalid numeric option");
    return n;
}
wd_endpoint bind_loopback(int fd) {
    wd_endpoint addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind failed");
    socklen_t size = sizeof(addr);
    require(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &size) == 0, "getsockname failed");
    return addr;
}
int socket_buffer(int fd, int option, unsigned requested) {
    int size = static_cast<int>(requested);
    require(setsockopt(fd, SOL_SOCKET, option, &size, sizeof(size)) == 0, "setsockopt failed");
    socklen_t length = sizeof(size);
    require(getsockopt(fd, SOL_SOCKET, option, &size, &length) == 0, "getsockopt failed");
    return size;
}
struct Result {
    uint64_t elapsed{}, offered{}, admitted{}, completed{}, validated{}, failed{}, duplicates{}, late{}, invalid{};
    uint64_t submit_calls{}, partial{}, peak{};
    int sndbuf{}, rcvbuf{};
};
// UDP sequence is benchmark metadata, not a production protocol header.
using Sequence = std::array<uint8_t, 8>;
Sequence sequence_bytes(uint64_t n) {
    Sequence b{}; for (unsigned i = 0; i < b.size(); ++i) b[i] = static_cast<uint8_t>(n >> (8 * i));
    return b;
}
uint64_t sequence_number(const uint8_t* data) {
    uint64_t n = 0; for (unsigned i = 0; i < Sequence{}.size(); ++i) n |= uint64_t(data[i]) << (8 * i);
    return n;
}
struct UdpBatch {
    Result& result;
    std::span<const uint8_t> payload;
    std::vector<uint8_t> seen;
    uint64_t base{}, end{}, received{}, callbacks{};
};
void udp_complete(void* data, bool success) {
    auto& b = *static_cast<UdpBatch*>(data);
    ++b.callbacks;
    if (success) ++b.result.completed; else ++b.result.failed;
}
bool udp_receive(void* data, const uint8_t* bytes, size_t size) {
    auto& b = *static_cast<UdpBatch*>(data);
    if (size != b.payload.size() + Sequence{}.size() ||
        !std::equal(b.payload.begin(), b.payload.end(), bytes + Sequence{}.size())) {
        ++b.result.invalid; return false;
    }
    const auto seq = sequence_number(bytes);
    if (seq < b.base) { ++b.result.late; return true; }
    if (seq >= b.end) { ++b.result.invalid; return false; }
    auto& seen = b.seen[static_cast<size_t>(seq - b.base)];
    if (seen) { ++b.result.duplicates; return true; }
    seen = 1; ++b.received; ++b.result.validated; return true;
}
Result udp_phase(const Options& o, unsigned seconds) {
    Result r;
    Fd tx(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)), rx(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    const auto addr = bind_loopback(rx.value);
    r.sndbuf = socket_buffer(tx.value, SO_SNDBUF, o.socket_bytes);
    r.rcvbuf = socket_buffer(rx.value, SO_RCVBUF, o.socket_bytes);
    std::unique_ptr<wd_buffer, decltype(&wd_buffer_release)> payload(wd_buffer_alloc(o.payload), wd_buffer_release);
    require(bool(payload), "payload allocation failed");
    std::span<uint8_t> bytes(wd_buffer_data(payload.get()), o.payload);
    wd::perf::fill(wd::perf::Kind::probe, WD_PERF_WORKLOAD_SEED, 0, bytes);
    UdpBatch batch{r, bytes, std::vector<uint8_t>(o.batch)};
    // Callback state and payload must outlive the sender, including exceptional teardown.
    wd_async_udp_sender* raw = nullptr;
    if (!wd_async_udp_sender_create(&raw, o.entries)) throw Unavailable("server UDP io_uring unavailable");
    std::unique_ptr<wd_async_udp_sender, decltype(&wd_async_udp_sender_destroy)> sender(raw, wd_async_udp_sender_destroy);
    if (!wd_async_udp_sender_ring_active(sender.get())) throw Unavailable("server UDP io_uring unavailable at setup");
    auto destroy_rx = [](ClientAsyncUdpReceiver* p) { client_async_udp_receiver_destroy(p); };
    std::unique_ptr<ClientAsyncUdpReceiver, decltype(destroy_rx)> receiver(
        client_async_udp_receiver_create(rx.value, o.entries, o.payload + Sequence{}.size()), destroy_rx);
    if (!receiver) throw Unavailable("client UDP io_uring unavailable");
    wd_async_udp_sender_perf_snapshot(sender.get(), true);
    client_async_udp_receiver_perf_snapshot(receiver.get(), true);
    const uint64_t start = wd_now_ns();
    while (wd_now_ns() - start < seconds * WD_NSEC_PER_SEC) {
        batch.base = r.offered; batch.end = batch.base + o.batch;
        batch.received = batch.callbacks = 0;
        std::fill(batch.seen.begin(), batch.seen.end(), 0);
        for (unsigned i = 0; i < o.batch; ++i) {
            const auto header = sequence_bytes(r.offered++);
            auto status = wd_async_udp_send_packet_owned(sender.get(), tx.value, &addr, header.data(), header.size(),
                                                        payload.get(), 0, o.payload, udp_complete, &batch);
            require(status == WD_ASYNC_UDP_SEND_QUEUED, "UDP admission failed");
            ++r.admitted;
        }
        (void)wd_async_udp_sender_flush(sender.get());
        const auto deadline = wd_now_ns() + WD_PERF_TRANSPORT_BATCH_TIMEOUT_MS * WD_NSEC_PER_MSEC;
        uint64_t send_done = 0;
        for (;;) {
            wd_async_udp_sender_reap(sender.get());
            require(wd_async_udp_sender_ring_active(sender.get()), "UDP syscall fallback");
            require(client_async_udp_receiver_drain(receiver.get(), &batch, udp_receive, o.batch), "UDP receive failed");
            const auto now = wd_now_ns();
            if (batch.callbacks == o.batch) {
                require(!r.failed, "UDP completion failed");
                if (!send_done) send_done = now;
                if (batch.received == o.batch || now - send_done >= WD_PERF_TRANSPORT_RX_GRACE_MS * WD_NSEC_PER_MSEC) break;
            }
            require(now < deadline, "UDP batch deadline exceeded");
        }
        require(wd_async_udp_sender_pending_packets(sender.get()) == 0, "UDP pending accounting mismatch");
    }
    r.elapsed = wd_now_ns() - start;
    wd_async_udp_sender_perf_snapshot(sender.get(), false);
    client_async_udp_receiver_perf_snapshot(receiver.get(), false);
    r.submit_calls = wd_async_udp_sender_submit_calls(sender.get());
    r.partial = wd_async_udp_sender_partial_submits(sender.get());
    r.peak = wd_async_udp_sender_inflight_max(sender.get());
    const auto stats = client_async_udp_receiver_stats(receiver.get());
    require(!stats.fatal && !stats.accounting_errors && !stats.failed && !stats.submit_failed, "UDP receiver accounting failure");
    require(r.completed == r.admitted && r.validated <= r.completed && r.invalid == 0, "UDP result accounting failure");
    return r;
}
Result tcp_phase(const Options& o, unsigned seconds) {
    Result r;
    Fd listener(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    const auto addr = bind_loopback(listener.value);
    require(listen(listener.value, 1) == 0, "listen failed");
    Fd tx(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    require(connect(tx.value, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "connect failed");
    Fd rx(accept4(listener.value, nullptr, nullptr, SOCK_CLOEXEC));
    r.sndbuf = socket_buffer(tx.value, SO_SNDBUF, o.socket_bytes);
    r.rcvbuf = socket_buffer(rx.value, SO_RCVBUF, o.socket_bytes);
    const bool server = o.mode == "tcp-server";
    wd_async_tcp_sender* raw = nullptr;
    if (server && !wd_async_tcp_sender_create(&raw, o.entries)) throw Unavailable("server TCP io_uring unavailable");
    std::unique_ptr<wd_async_tcp_sender, decltype(&wd_async_tcp_sender_destroy)> ss(raw, wd_async_tcp_sender_destroy);
    auto destroy_client = [](ClientAsyncTcpSender* p) { if (p) (void)client_async_tcp_sender_destroy(p); };
    std::unique_ptr<ClientAsyncTcpSender, decltype(destroy_client)> cs(
        server ? nullptr : client_async_tcp_sender_create(o.entries, 0), destroy_client);
    if (!server && !cs) throw Unavailable("client TCP io_uring unavailable");
    if (server ? !wd_async_tcp_sender_ring_active(ss.get()) : !client_async_tcp_sender_ring_active(cs.get()))
        throw Unavailable("TCP io_uring unavailable at setup");
    const uint16_t type = server ? WD_MSG_LINK_PROBE_PING : WD_MSG_LINK_PROBE_PONG;
    constexpr size_t frame_size = WD_TCP_HEADER_WIRE_SIZE + sizeof(wd_link_probe_payload);
    std::vector<uint8_t> buffer(o.batch * frame_size);
    if (server) wd_async_tcp_sender_perf_snapshot(ss.get(), true);
    else client_async_tcp_sender_perf_snapshot(cs.get(), true);
    const auto start = wd_now_ns();
    while (wd_now_ns() - start < seconds * WD_NSEC_PER_SEC) {
        const auto base = r.offered;
        for (unsigned i = 0; i < o.batch; ++i) {
            wd_link_probe_payload p{}; p.session_id = 1; p.connection_token = 1;
            p.sequence = static_cast<uint32_t>(r.offered); p.timestamp_ns = r.offered++;
            bool ok = server ? wd_async_tcp_send_message(ss.get(), tx.value, type, &p, sizeof(p)) :
                client_async_tcp_send_message(cs.get(), tx.value, type, &p, sizeof(p));
            require(ok, "TCP admission failed"); ++r.admitted;
        }
        size_t got = 0;
        const auto deadline = wd_now_ns() + WD_PERF_TRANSPORT_BATCH_TIMEOUT_MS * WD_NSEC_PER_MSEC;
        do {
            if (server) {
                wd_async_tcp_sender_reap(ss.get());
                require(wd_async_tcp_sender_ring_active(ss.get()), "server TCP syscall fallback");
                r.completed = wd_async_tcp_sender_completed(ss.get()); r.failed = wd_async_tcp_sender_failed(ss.get());
            } else {
                client_async_tcp_sender_reap(cs.get());
                const auto stats = client_async_tcp_sender_stats(cs.get());
                require(client_async_tcp_sender_ring_active(cs.get()), "client TCP syscall fallback");
                r.completed = stats.completed; r.failed = stats.failed;
            }
            if (got < buffer.size()) {
                const auto n = recv(rx.value, buffer.data() + got, buffer.size() - got, MSG_DONTWAIT);
                if (n > 0) got += static_cast<size_t>(n);
                else require(n < 0 && (errno == EAGAIN || errno == EINTR), "TCP receive failed");
            }
            require(!r.failed && wd_now_ns() < deadline, "TCP completion failed or deadline exceeded");
        } while (got != buffer.size() || r.completed != r.admitted);
        for (unsigned i = 0; i < o.batch; ++i) {
            const auto* frame = buffer.data() + i * frame_size;
            wd_tcp_header header{}; wd_link_probe_payload p{};
            require(wd_tcp_header_decode(frame, &header) && header.magic == WD_TCP_MAGIC &&
                    header.protocol_version == WD_PROTOCOL_VERSION && header.message_type == type && header.payload_size == sizeof(p), "invalid TCP frame");
            std::memcpy(&p, frame + WD_TCP_HEADER_WIRE_SIZE, sizeof(p));
            require(p.session_id == 1 && p.connection_token == 1 && p.timestamp_ns == base + i &&
                    p.sequence == static_cast<uint32_t>(base + i), "invalid TCP payload");
            ++r.validated;
        }
    }
    r.elapsed = wd_now_ns() - start;
    if (server) wd_async_tcp_sender_perf_snapshot(ss.get(), false);
    else client_async_tcp_sender_perf_snapshot(cs.get(), false);
    if (server) { r.partial = wd_async_tcp_sender_partial_resubmits(ss.get()); r.peak = wd_async_tcp_sender_inflight_max(ss.get()); }
    else { const auto stats = client_async_tcp_sender_stats(cs.get()); r.partial = stats.partial_resubmits; r.peak = stats.inflight_max; }
    require(r.completed == r.admitted && r.validated == r.completed, "TCP result accounting failure");
    return r;
}
} // namespace
int main(int argc, char** argv) try {
    Options o;
    if (argc == 2 && std::string_view(argv[1]) == "--defaults") {
        std::cout << "{\"warmup\":" << o.warmup << ",\"duration\":" << o.duration << ",\"repeats\":" << o.repeats
                  << ",\"entries\":" << o.entries << ",\"batch\":" << o.batch << ",\"payload\":" << o.payload
                  << ",\"socket-bytes\":" << o.socket_bytes << "}\n";
        return 0;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]); require(++i < argc, "missing option value");
        if (arg == "--mode") o.mode = argv[i];
        else if (arg == "--warmup") o.warmup = number(argv[i], WD_PERF_MAX_SECONDS);
        else if (arg == "--duration") o.duration = number(argv[i], WD_PERF_MAX_SECONDS);
        else if (arg == "--repeats") o.repeats = number(argv[i], WD_PERF_MAX_REPEATS);
        else if (arg == "--entries") o.entries = number(argv[i], WD_CLIENT_ASYNC_UDP_DEFAULT_DRAIN_BATCH);
        else if (arg == "--batch") o.batch = number(argv[i], WD_CLIENT_ASYNC_UDP_DEFAULT_DRAIN_BATCH);
        else if (arg == "--payload") o.payload = number(argv[i], WD_IPV4_UDP_PAYLOAD_MAX - Sequence{}.size());
        else if (arg == "--socket-bytes") o.socket_bytes = number(argv[i], INT32_MAX);
        else throw std::invalid_argument("unknown option");
    }
    require(o.mode == "udp" || o.mode == "tcp-server" || o.mode == "tcp-client", "invalid mode");
    require(o.duration && o.repeats && o.batch && o.payload && o.socket_bytes && o.entries >= WD_ASYNC_MIN_RING_ENTRIES && o.batch <= o.entries,
            "invalid transport configuration");
    const auto phase = o.mode == "udp" ? udp_phase : tcp_phase;
    const auto payload_size = o.mode == "udp" ? o.payload : sizeof(wd_link_probe_payload);
    std::cout << "schema,mode,repeat,instrumented,elapsed_ns,payload_size,offered,admitted,kernel_completed,peer_validated,failed,duplicates,late,invalid,payload_bytes,submit_calls,partial,peak,sndbuf,rcvbuf,entries,batch\n";
    for (unsigned i = 0; i < o.repeats; ++i) {
        if (o.warmup) { std::cerr << "wd_perf_phase warmup " << i << '\n'; (void)phase(o, o.warmup); }
        std::cerr << "wd_perf_phase measure " << i << '\n';
        const auto r = phase(o, o.duration);
        require(r.offered && r.elapsed && r.validated, "empty measured workload");
        std::cout << "1," << o.mode << ',' << i << ',' << WD_URING_PERF_ENABLED << ',' << r.elapsed << ',' << payload_size << ','
                  << r.offered << ',' << r.admitted << ',' << r.completed << ',' << r.validated << ',' << r.failed << ','
                  << r.duplicates << ',' << r.late << ',' << r.invalid << ',' << r.validated * payload_size << ',';
        if (o.mode == "udp") std::cout << r.submit_calls;
        std::cout << ',' << r.partial << ',' << r.peak << ',' << r.sndbuf << ',' << r.rcvbuf << ',' << o.entries << ',' << o.batch << '\n';
    }
    return 0;
} catch (const Unavailable& e) { std::cerr << e.what() << '\n'; return 77; }
  catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
