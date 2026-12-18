#pragma once
#include <array>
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
        DWORD timeout = 3000;
        BOOL yes = TRUE;
        require(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout)) &&
                !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), sizeof(timeout)),
                "Cannot configure socket timeouts");
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&yes), sizeof(yes));
        connectTo(address);
    }

    void sendAll(const char* data, int size) {
        while (size) {
            int n = send(fd, data, size, 0);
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
        int n = recv(fd, data, int(space), 0);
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

    void service() {
        if (!tls) return;
        int rc = wd_security_tls_rekey_step(tls, GetTickCount64());
        require(rc >= 0 || rc == -EAGAIN, "TLS key update failed");
        drain();
    }

    // Return zero for a partial TLS record. Always drain buffered plaintext
    // before waiting for another socket notification.
    int read(uint8_t* out, int size, bool ready) {
        if (!tls) {
            if (!ready) return 0;
            int n = recv(fd, reinterpret_cast<char*>(out), size, 0);
            require(n > 0, "Server disconnected");
            return n;
        }
        if (ready) feed();
        for (;;) {
            auto n = wd_security_tls_read(tls, out, size);
            drain();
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

    void frame(uint16_t type, const void* payload, uint32_t size, bool security = false) {
        wd_tcp_header h{WD_TCP_MAGIC, WD_PROTOCOL_VERSION, type, size};
        if (security) {
            require(tls != nullptr, "Missing secure channel");
            h.magic = WD_SECURITY_TCP_MAGIC;
            h.protocol_version = WD_SECURITY_PROTOCOL_VERSION;
        }
        write(&h, sizeof(h));
        write(payload, int(size));
    }

    template<class T> void message(uint16_t type, const T& data) {
        frame(type, &data, sizeof(data));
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
