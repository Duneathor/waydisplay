#pragma once
#include <array>
#include <deque>
#include <vector>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include "settings.hpp"
extern "C" {
#include "wd_security_binding.h"
#include "wd_security_lite.h"
#include "wd_security_rekey.h"
}

namespace waydisplay {

inline void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Socket {
    SOCKET fd = INVALID_SOCKET;
    wd_security_tls* tls = nullptr;
    wd_security_binding* binding = nullptr;
    struct Pending {
        std::vector<uint8_t> bytes;
        size_t sent = 0;
        bool motion = false;
    };
    std::deque<Pending> queue;
    size_t queued = 0;
    std::array<char, 16384> encrypted{};
    size_t offset = 0, available = 0;
    bool live = false;

    Socket() = default;
    Socket(const Socket&) = delete;
    ~Socket() {
        wd_security_binding_destroy(binding);
        wd_security_tls_destroy(tls);
        if (fd != INVALID_SOCKET) closesocket(fd);
    }

    void open(int type) {
        fd = socket(AF_INET, type, 0);
        require(fd != INVALID_SOCKET, "Cannot create socket");
    }

    void connectTo(const sockaddr_in& address) {
        require(!connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), "Connection failed");
    }

    void tcp(const sockaddr_in& address) {
        open(SOCK_STREAM);
        BOOL yes = TRUE;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&yes), sizeof(yes));
        u_long mode = 1;
        require(!ioctlsocket(fd, FIONBIO, &mode), "Cannot configure TCP socket");
        if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address))) {
            require(WSAGetLastError() == WSAEWOULDBLOCK, "Connection failed");
            fd_set writable{}, failed{};
            FD_SET(fd, &writable);
            FD_SET(fd, &failed);
            timeval deadline{3, 0};
            require(select(0, nullptr, &writable, &failed, &deadline) > 0 && FD_ISSET(fd, &writable),
                    "TCP connection failed or timed out");
        }
    }

    // During bootstrap there is no viewer yet. Wait only on the operation
    // requested by the handshake and keep the Winsock descriptor nonblocking.
    bool waitHandshake(bool writing, uint64_t end) {
        auto now = GetTickCount64();
        if (now >= end) return false;
        auto remaining = end - now;
        timeval tv{long(remaining / 1000), long(remaining % 1000) * 1000};
        fd_set ready{};
        FD_SET(fd, &ready);
        return select(0, writing ? nullptr : &ready, writing ? &ready : nullptr, nullptr, &tv) > 0;
    }

    void activate() { live = true; }

    void sendAll(const char* data, int size) {
        const auto end = GetTickCount64() + WD_SECURITY_HANDSHAKE_TIMEOUT_MS;
        while (size) {
            int n = send(fd, data, size, 0);
            if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK && waitHandshake(true, end)) continue;
            require(n > 0, "Connection lost during send");
            data += n;
            size -= n;
        }
    }

    void drain() {
        char data[16384];
        while (wd_security_tls_output_pending(tls)) {
            auto n = wd_security_tls_drain(tls, data, sizeof(data));
            require(n > 0, "TLS output failed");
            sendAll(data, int(n));
        }
    }

    void feed() {
        char data[16384];
        auto space = std::min(sizeof(data), wd_security_tls_input_space(tls));
        if (live && !space) return;
        int n = recv(fd, data, int(space), 0);
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            if (live) return;
            require(waitHandshake(false, GetTickCount64() + WD_SECURITY_HANDSHAKE_TIMEOUT_MS), "TLS handshake timed out");
            n = recv(fd, data, int(space), 0);
        }
        require(n > 0 && wd_security_tls_feed(tls, data, n) == n, "TLS connection closed or timed out");
    }

    template<class Step> int drive(Step step, const char* failure) {
        for (;;) {
            int result = step(GetTickCount64());
            bool writing = wd_security_tls_output_pending(tls) != 0;
            drain();
            if (result > 0) return result;
            require(!result || result == -EAGAIN, failure);
            if (result == -EAGAIN && !writing) feed();
        }
    }

    void handshake(wd_security_channel_class channel, const wd_security_pin& pin) {
        require(!wd_security_tls_connect(&tls, channel, &pin, GetTickCount64()), "TLS profile unavailable");
        drive([&](auto now) { return wd_security_tls_handshake(tls, now); },
              "TLS verification failed. Check the fingerprint and server mode.");
    }

    bool writable() const {
        return available || (tls && wd_security_tls_output_pending(tls)) || !queue.empty();
    }

    int transmit(const void* bytes, size_t size) {
        int n = send(fd, static_cast<const char*>(bytes), int(size), 0);
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) return 0;
        require(n > 0, "Connection lost during send");
        return n;
    }

    // Limit each channel's turn, including a large clipboard write. Keep
    // unsent ciphertext separate so partial writes never repeat a TLS record.
    void service() {
        if (tls) {
            int rc = wd_security_tls_rekey_step(tls, GetTickCount64());
            require(rc >= 0 || rc == -EAGAIN, "TLS key update failed");
            if (!live) return drain();
        }
        if (!live) return;
        for (unsigned step = 0; step < 64; ++step) {
            if (tls && (available || wd_security_tls_output_pending(tls))) {
                if (!available) {
                    auto n = wd_security_tls_drain(tls, encrypted.data(), encrypted.size());
                    require(n > 0, "TLS output failed");
                    available = size_t(n);
                    offset = 0;
                }
                int n = transmit(encrypted.data() + offset, available);
                if (!n) return;
                offset += n;
                available -= n;
                continue;
            }
            if (queue.empty()) return;
            auto& front = queue.front();
            front.motion = false; // SSL retries must use identical bytes.
            auto* data = front.bytes.data() + front.sent;
            size_t remaining = std::min<size_t>(16384, front.bytes.size() - front.sent);
            auto n = tls ? wd_security_tls_write(tls, data, remaining) : transmit(data, remaining);
            if (!n || n == -EAGAIN) return;
            require(n > 0, "Encrypted send failed");
            queued -= n;
            front.sent += n;
            if (front.sent == front.bytes.size()) queue.pop_front();
        }
    }

    // Return zero for a partial TLS record. Always drain buffered plaintext
    // before waiting for another socket notification.
    int read(uint8_t* out, int size, bool ready) {
        if (!tls) {
            if (!ready) return 0;
            int n = recv(fd, reinterpret_cast<char*>(out), size, 0);
            if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) return 0;
            require(n > 0, "Server disconnected");
            return n;
        }
        if (ready) feed();
        for (;;) {
            auto n = wd_security_tls_read(tls, out, size);
            if (live) {
                if (n == -EAGAIN) return 0;
            } else drain();
            if (n == -EAGAIN && wd_security_tls_retry_operation(tls) == WD_SECURITY_TLS_RETRY_READ) continue;
            if (n == -EAGAIN) return 0;
            require(n > 0, "Encrypted channel closed");
            return int(n);
        }
    }

    void write(const void* source, int length) {
        auto data = static_cast<const char*>(source);
        if (!tls) return sendAll(data, length);
        while (length) {
            int n = drive([&](auto) {
                auto written = wd_security_tls_write(tls, data, length);
                return written ? int(written) : -EPIPE;
            }, "Encrypted send failed");
            data += n;
            length -= n;
        }
    }

    void frame(uint16_t type, const void* payload, uint32_t size, bool security = false, bool motion = false) {
        wd_tcp_header h{WD_TCP_MAGIC, WD_PROTOCOL_VERSION, type, size};
        if (security) {
            require(tls != nullptr, "Missing secure channel");
            h.magic = WD_SECURITY_TCP_MAGIC;
            h.protocol_version = WD_SECURITY_PROTOCOL_VERSION;
        }
        if (live) {
            if (motion && !queue.empty() && queue.back().motion) {
                queued -= queue.back().bytes.size();
                queue.pop_back();
            }
            require(queued + sizeof(h) + size <= 4u * 1024 * 1024 && queue.size() < 8192,
                    "Peer stalled: outgoing queue full");
            auto& p = queue.emplace_back();
            p.motion = motion;
            p.bytes.resize(sizeof(h) + size);
            std::memcpy(p.bytes.data(), &h, sizeof(h));
            if (size) std::memcpy(p.bytes.data() + sizeof(h), payload, size);
            queued += p.bytes.size();
            return;
        }
        write(&h, sizeof(h));
        write(payload, int(size));
    }

    template<class T> void message(uint16_t type, const T& data, bool motion = false) {
        frame(type, &data, sizeof(data), false, motion);
    }
};

struct Path {
    uint16_t port = 0;
    bool replied = false;
    bool ready = false;
    wd_security_rekey tx{}, rx{};
    ~Path() {
        wd_security_rekey_clear(&tx);
        wd_security_rekey_clear(&rx);
    }
};

struct Security {
    wd_security_lite* lite = nullptr;
    wd_security_backend* backend = nullptr;
    wd_security_auth* auth = nullptr;
    wd_security_keys* keys = nullptr;
    uint8_t sid[WD_SECURITY_SID_BYTES]{};
    wd_security_pin pin{};
    uint16_t localPort = 0;

    ~Security() {
        wd_lite_destroy(lite);
        wd_security_keys_destroy(keys);
        wd_security_auth_destroy(auth);
        wd_security_backend_destroy(backend);
    }

    void start(Socket& control, Settings& settings) {
        localPort = settings.udp;
        if (settings.mode == Mode::Off) return;
        if (settings.mode == Mode::Lite) {
            lite = wd_lite_client_create([](void* context, unsigned char* out, size_t capacity, size_t* length) {
                auto& s = *static_cast<Settings*>(context);
                if (s.length > capacity) return -1;
                std::memcpy(out, s.password, s.length);
                *length = s.length;
                return 0;
            }, &settings);
            settings.clear();
            require(lite != nullptr, "Invalid password");
            return;
        }
        pin = settings.pin;
        require(wd_security_backend_create(&backend) == WD_SECURITY_BACKEND_OK, "OpenSSL security profile unavailable");
        control.handshake(WD_SECURITY_CHANNEL_CONTROL, pin);
        int rc = wd_security_auth_client_create(&auth, control.tls, settings.password, settings.length, GetTickCount64());
        settings.clear();
        require(!rc, "Unable to start password login");
        control.drive([&](auto now) { return wd_security_auth_step(auth, now); }, "Password rejected");
        require(!wd_security_auth_sid(auth, sid) && !wd_security_keys_create(&keys, backend, auth) &&
                !wd_security_auth_begin_negotiation(auth, GetTickCount64()), "Session authorization failed");
    }

    template<class T> void hello(Socket& socket, uint16_t type, const T& data) {
        socket.message(type, data);
        if (!lite) return;
        wd_lite_exchange exchange{};
        auto end = GetTickCount64() + WD_SECURITY_AUTH_TIMEOUT_MS;
        int rc;
        do {
            rc = wd_lite_step(lite, &exchange, socket.fd, type, &data, sizeof(data));
            if (!rc && !socket.waitHandshake((exchange.events & POLLOUT) != 0, end)) break;
        } while (!rc && GetTickCount64() < end);
        SecureZeroMemory(&exchange, sizeof(exchange));
        require(rc == 1, "Password proof failed. Check the password and server mode.");
    }

    void bindChannel(Socket& socket, wd_security_channel_class channel) {
        if (!keys) return;
        socket.handshake(channel, pin);
        require(!wd_security_keys_allow(keys, channel, 1) &&
                !wd_security_binding_create(&socket.binding, keys, socket.tls, GetTickCount64()), "Cannot bind TLS channel");
        int rc = socket.drive([&](auto now) { return wd_security_binding_step(socket.binding, now); },
                              "Channel authentication failed");
        require(rc == 2 && !wd_security_binding_commit(socket.binding, GetTickCount64()) &&
                wd_security_binding_current(socket.binding), "Channel binding rejected");
    }
};
} // namespace waydisplay
