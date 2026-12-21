#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "tiles.hpp"
#include "transport.hpp"
#include "waydisplay/wd_protocol_dispatch.h"
#include <array>
#include <cstdio>
#include <stdexcept>

namespace waydisplay {

struct Connection {
    Surface surface;
    Socket control;
    Security security;
    Socket input, selection, udp;
    Path paths[2];
    bool probed[2]{};
    std::array<uint8_t, WD_IPV4_UDP_PAYLOAD_MAX> plain{};
    sockaddr_in server{};
    std::array<uint8_t, WD_IPV4_UDP_PAYLOAD_MAX> buffer{};
    std::vector<uint8_t> stream;
    uint64_t nextRepair = 0;
    uint64_t datagrams = 0;
    uint8_t requested = WD_TILE_AUTO;
    bool receivedTile = false;
    bool tcpDirty = false;
    bool logging = false;

    void start(Settings& settings) {
        logging = settings.logging;
        if (logging) std::printf("Server %s TCP %u, local UDP %u, security %s, protocol %u\n",
            settings.address, unsigned(settings.tcp), unsigned(settings.udp),
            settings.mode == Mode::Off ? "off" : settings.mode == Mode::Lite ? "lite" : "full", unsigned(WD_PROTOCOL_VERSION));
        server.sin_family = AF_INET;
        server.sin_port = htons(settings.tcp);
        if (inet_pton(AF_INET, settings.address, &server.sin_addr) != 1) throw std::runtime_error("Expected server IPv4 address");
        requested = settings.tileTransport;
        if (requested != WD_TILE_TCP) {
            try {
                udp.open(SOCK_DGRAM);
                int capacity = 4 * 1024 * 1024;
                setsockopt(udp.fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&capacity), sizeof(capacity));
                sockaddr_in local{};
                local.sin_family = AF_INET;
                local.sin_port = htons(settings.udp);
                if (bind(udp.fd, reinterpret_cast<sockaddr*>(&local), sizeof(local))) throw std::runtime_error("Cannot bind local UDP port");
                // Handling a control probe can drain UDP after select reported it ready.
                u_long nonblocking = 1;
                require(!ioctlsocket(udp.fd, FIONBIO, &nonblocking), "Cannot configure UDP socket");
            } catch (const std::runtime_error&) {
                if (requested != WD_TILE_AUTO) throw;
                std::puts("UDP socket unavailable, requesting TCP tiles");
                requested = WD_TILE_TCP;
            }
        }
        control.tcp(server);
        if (logging) std::puts("TCP control connection established.");
        wd_client_hello_payload hello{};
        hello.tile_transport = requested;
        hello.client_udp_port = settings.udp;
        hello.video_mode = WD_VIDEO_MODE_OFF;
        security.start(control, settings);
        security.hello(control, WD_MSG_CLIENT_HELLO, hello);
        const auto deadline = GetTickCount64() + WD_TCP_NEGOTIATION_TIMEOUT_MS;
        while (!surface.config.session_id) {
            if (GetTickCount64() >= deadline) throw std::runtime_error("Server negotiation timed out");
            pollNetwork(100);
        }
    }

    // Each authenticated offer fixes a single peer endpoint and key domain.
    void securityFrame(uint16_t type, const uint8_t* data, size_t size) {
        require(security.keys && size >= 17 && !std::memcmp(data, security.sid, 16) &&
                (data[16] == 1 || data[16] == 2), "Invalid secure session or path");
        auto domain = wd_security_udp_domain(data[16]);
        auto& path = paths[data[16] - 1];
        const auto now = GetTickCount64();
        if (type == WD_SECURITY_MSG_PATH_OFFER) {
            require(!surface.config.session_id && !path.port && size == sizeof(wd_security_path_offer_wire) &&
                    decode<uint16_t>(data + 19) == security.localPort, "Unexpected UDP path");
            path.port = decode<uint16_t>(data + 17);
            require(path.port && !wd_security_rekey_init(&path.tx, security.keys, domain,
                        WD_SECURITY_DIRECTION_CLIENT_TO_SERVER, WD_SECURITY_UDP_SEAL, now) &&
                    !wd_security_rekey_init(&path.rx, security.keys, domain,
                        WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, WD_SECURITY_UDP_OPEN, now), "Cannot initialize UDP security");
        } else if (type == WD_SECURITY_MSG_PATH_OK) {
            require(!surface.config.session_id && path.replied && !path.ready &&
                    size == sizeof(wd_security_path_ok_wire), "Unexpected UDP confirmation");
            path.ready = true;
        } else {
            require(path.ready && type >= WD_SECURITY_MSG_REKEY_PREPARE && type <= WD_SECURITY_MSG_REKEY_REQUEST &&
                    size == (type == WD_SECURITY_MSG_REKEY_REQUEST ? sizeof(wd_security_rekey_request_wire) :
                             sizeof(wd_security_rekey_transition_wire)), "Unexpected security message");
            auto& r = data[17] == path.rx.direction ? path.rx : path.tx;
            require(data[17] == r.direction && !wd_security_rekey_receive(&r, type, decode<uint32_t>(data + 18),
                    type == WD_SECURITY_MSG_REKEY_REQUEST ? 0 : decode<uint32_t>(data + 22), now), "Invalid UDP key update");
        }
    }

    void rotate(wd_security_rekey& r) {
        int type = wd_security_rekey_service(&r, GetTickCount64());
        require(type >= 0, "UDP key update timed out");
        if (!type) return;
        wd_security_rekey_transition_wire w{};
        std::memcpy(w.sid, security.sid, sizeof(w.sid));
        w.domain = uint8_t(r.domain);
        w.direction = uint8_t(r.direction);
        bool request = type == WD_SECURITY_MSG_REKEY_REQUEST;
        uint32_t old = request ? r.epoch : r.target - 1;
        std::memcpy(w.old_epoch_le, &old, 4);
        std::memcpy(w.next_epoch_le, &r.target, 4);
        control.frame(uint16_t(type), &w, request ? sizeof(wd_security_rekey_request_wire) : sizeof(w), true);
        wd_security_rekey_sent(&r, uint16_t(type));
        if (type == WD_SECURITY_MSG_REKEY_ACTIVATE) wd_security_rekey_activated(&r);
    }

    int openPacket(Path& path, int n, wd_security_udp_class kind) {
        size_t bytes = 0;
        wd_security_udp_packet packet{};
        if (!path.port || n <= 0 || wd_security_rekey_open(&path.rx, WD_SECURITY_UDP_CLASS_MASK(kind),
                buffer.data(), n, plain.data(), plain.size(), &bytes, &packet, GetTickCount64())) return 0;
        return int(bytes);
    }

    void challenge() {
        sockaddr_in from{};
        int len = sizeof(from);
        int n = recvfrom(udp.fd, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0,
                         reinterpret_cast<sockaddr*>(&from), &len);
        if (n <= 0 || from.sin_addr.s_addr != server.sin_addr.s_addr) return;
        for (int i = 0; i < 2; ++i) {
            auto& path = paths[i];
            if (path.ready || !path.port || htons(path.port) != from.sin_port) continue;
            if (openPacket(path, n, i ? WD_SECURITY_UDP_MTU_CHALLENGE : WD_SECURITY_UDP_MAIN_CHALLENGE)
                != WD_SECURITY_PATH_TOKEN_BYTES) continue;
            size_t size = 0;
            require(!wd_security_udp_seal(path.tx.current, i ? WD_SECURITY_UDP_MTU_RESPONSE : WD_SECURITY_UDP_MAIN_RESPONSE,
                plain.data(), WD_SECURITY_PATH_TOKEN_BYTES, buffer.data(), buffer.size(), &size, GetTickCount64()),
                "Cannot authenticate UDP response");
            if (sendto(udp.fd, reinterpret_cast<char*>(buffer.data()), int(size), 0,
                       reinterpret_cast<sockaddr*>(&from), len) == int(size)) path.replied = true;
        }
    }

    void probe(uint8_t session, uint64_t token, uint16_t count, uint16_t payload, uint16_t duration, bool mtu) {
        if (!count || count > UINT8_MAX || (!mtu && (!payload || duration > 5000)))
            throw std::runtime_error("Invalid probe");
        auto& path = paths[mtu ? 1 : 0];
        require(!probed[mtu] && (!security.keys || path.ready), "Unexpected probe");
        probed[mtu] = true;
        uint16_t largest = 0;
        uint32_t packets = 0;
        uint64_t bytes = 0;
        const auto deadline = GetTickCount64() + (mtu ? WD_NET_MTU_PROBE_CLIENT_DEADLINE_NS / WD_NSEC_PER_MSEC :
                                                 duration + WD_NET_THROUGHPUT_DEADLINE_PADDING_MS);
        while (GetTickCount64() < deadline && (count == UINT8_MAX || packets < count)) {
            fd_set read{};
            FD_SET(udp.fd, &read);
            timeval timeout{0, 10000};
            if (select(0, &read, nullptr, nullptr, &timeout) <= 0) continue;
            sockaddr_in from{};
            int length = sizeof(from);
            int n = recvfrom(udp.fd, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0,
                             reinterpret_cast<sockaddr*>(&from), &length);
            int wireSize = n;
            if (security.keys) {
                if (from.sin_port != htons(path.port) || from.sin_addr.s_addr != server.sin_addr.s_addr) continue;
                n = openPacket(path, n, mtu ? WD_SECURITY_UDP_MTU : WD_SECURITY_UDP_THROUGHPUT);
            }
            wd_udp_tile_packet_decoded h{};
            if (n <= 0 || from.sin_addr.s_addr != server.sin_addr.s_addr || !wd_udp_tile_packet_decode(security.keys ? plain.data() : buffer.data(), n, &h) ||
                h.session_id != session || h.connection_token != token || h.tile_pkt_count != count ||
                h.tile_id != (mtu ? WD_UDP_TILE_ID_MTU_PROBE : WD_UDP_TILE_ID_THROUGHPUT_PROBE) ||
                h.payload_size != h.tile_payload_size || (!mtu && h.payload_size != payload)) continue;
            int usable = security.keys && mtu ? n - int(WD_UDP_TILE_HEADER_MAX_SIZE) : h.payload_size;
            if (usable > largest) largest = uint16_t(usable);
            ++packets;
            bytes += wireSize;
        }
        if (logging) std::printf("UDP %s probe: %u valid packets, %llu bytes\n",
            mtu ? "MTU" : "throughput", unsigned(packets), static_cast<unsigned long long>(bytes));
        if (mtu) control.message(WD_MSG_MTU_PROBE_RESULT, wd_mtu_probe_result_payload{session, token, largest});
        else control.message(WD_MSG_THROUGHPUT_PROBE_RESULT,
                             wd_throughput_probe_result_payload{session, token, bytes, packets, duration});
    }

    void configure(wd_server_config_payload c) {
        const bool initial = surface.config.session_id == 0;
        require(wd_tile_transport_matches(requested, c.tile_transport), "Unrequested tile transport");
        if (!surface.configure(c)) throw std::runtime_error("Unsupported server configuration");
        if (initial) {
            if (logging) std::printf("Tile transport: selected=%s\n", c.tile_transport == WD_TILE_TCP ? "tcp" : "udp");
            if (c.tile_transport == WD_TILE_UDP) {
                auto remote = server;
                remote.sin_port = htons(c.server_udp_port);
                if (security.keys) require(paths[0].ready && c.server_udp_port == paths[0].port, "Unverified UDP endpoint");
                udp.connectTo(remote);
                if (logging) std::printf("Expecting tile datagrams from server UDP port %u\n", unsigned(c.server_udp_port));
            }
            input.tcp(server);
            security.bindChannel(input, WD_SECURITY_CHANNEL_INPUT);
            security.hello(input, WD_MSG_INPUT_CHANNEL_HELLO, wd_input_channel_hello_payload{c.session_id, c.connection_token});
            selection.tcp(server);
            security.bindChannel(selection, WD_SECURITY_CHANNEL_SELECTION);
            security.hello(selection, WD_MSG_SELECTION_CHANNEL_HELLO, wd_selection_channel_hello_payload{c.session_id, c.connection_token});
        }
        if (initial && security.keys)
            require(!wd_security_auth_mark_active(security.auth, GetTickCount64()), "Session expired");
        control.message(WD_MSG_CONFIG_APPLIED, wd_config_applied_payload{c.session_id, c.connection_token, c.config_epoch});
        std::printf("%s: %ux%u software tiles\n", initial ? "Connected" : "Applied server display",
                    unsigned(c.width), unsigned(c.height));
        std::fflush(stdout);
    }

    template<class T> static T decode(const uint8_t* data) {
        T result{};
        std::memcpy(&result, data, sizeof(result));
        return result;
    }

    // Validate the channel, phase and wire size before reading a typed payload.
    void receiveControl(int n) {
        stream.insert(stream.end(), buffer.begin(), buffer.begin() + n);
        size_t pos = 0;
        while (stream.size() - pos >= sizeof(wd_tcp_header)) {
            auto h = decode<wd_tcp_header>(stream.data() + pos);
            if (h.magic == WD_SECURITY_TCP_MAGIC && security.keys) {
                require(h.protocol_version == WD_SECURITY_PROTOCOL_VERSION && h.payload_size <= WD_SECURITY_TCP_PAYLOAD_WIRE_MAX,
                        "Invalid security header");
                if (stream.size() - pos < sizeof(h) + h.payload_size) break;
                securityFrame(h.message_type, stream.data() + pos + sizeof(h), h.payload_size);
                pos += sizeof(h) + h.payload_size;
                continue;
            }
            auto phase = surface.config.session_id ? WD_PROTOCOL_PHASE_ESTABLISHED : WD_PROTOCOL_PHASE_NEGOTIATION;
            if (h.magic != WD_TCP_MAGIC || h.protocol_version != WD_PROTOCOL_VERSION ||
                !wd_protocol_message_allowed(h.message_type, WD_PROTOCOL_CHANNEL_CONTROL, phase,
                                             WD_PROTOCOL_SERVER_TO_CLIENT, h.payload_size))
                throw std::runtime_error("Invalid control frame or incompatible server");
            if (stream.size() - pos < sizeof(h) + h.payload_size) break;
            const auto* data = stream.data() + pos + sizeof(h);
            switch (h.message_type) {
            case WD_MSG_TCP_TILE:
                require(surface.config.tile_transport == WD_TILE_TCP && wd_tcp_tile_valid(data, h.payload_size),
                        "Unexpected or malformed TCP tile");
                if (surface.packet(data, h.payload_size)) tcpDirty = receivedTile = true;
                break;
            case WD_MSG_MTU_PROBE_START: {
                require(requested != WD_TILE_TCP, "Unexpected UDP probe");
                auto p = decode<wd_mtu_probe_start_payload>(data);
                probe(p.session_id, p.connection_token, p.probe_count, 0, 0, true);
                break;
            }
            case WD_MSG_THROUGHPUT_PROBE_START: {
                require(requested != WD_TILE_TCP, "Unexpected UDP probe");
                auto p = decode<wd_throughput_probe_start_payload>(data);
                probe(p.session_id, p.connection_token, p.probe_count, p.payload_size, p.duration_ms, false);
                break;
            }
            case WD_MSG_LINK_PROBE_PING:
                control.message(WD_MSG_LINK_PROBE_PONG, decode<wd_link_probe_payload>(data));
                break;
            case WD_MSG_SERVER_CONFIG: configure(decode<wd_server_config_payload>(data)); break;
            case WD_MSG_TILE_GENERATION_SUMMARY: surface.summary(data, h.payload_size); break;
            }
            pos += sizeof(h) + h.payload_size;
        }
        stream.erase(stream.begin(), stream.begin() + pos);
    }

    bool pollNetwork(int waitMs) {
        fd_set read{};
        FD_SET(control.fd, &read);
        if (requested != WD_TILE_TCP && security.keys && !surface.config.session_id) FD_SET(udp.fd, &read);
        if (surface.config.session_id) {
            FD_SET(selection.fd, &read);
            FD_SET(input.fd, &read);
            if (surface.config.tile_transport == WD_TILE_UDP) FD_SET(udp.fd, &read);
        }
        timeval timeout{0, waitMs * 1000};
        if (select(0, &read, nullptr, nullptr, &timeout) < 0) throw std::runtime_error("Socket wait failed");
        auto epoch = surface.config.config_epoch;
        control.service();
        bool ready = FD_ISSET(control.fd, &read);
        while (int n = control.read(buffer.data(), int(buffer.size()), ready)) {
            receiveControl(n);
            ready = false;
        }
        if (!surface.config.session_id) {
            if (requested != WD_TILE_TCP && security.keys && FD_ISSET(udp.fd, &read)) challenge();
            return false;
        }
        if (surface.config.tile_transport == WD_TILE_UDP && security.keys) {
            rotate(paths[0].rx);
            rotate(paths[0].tx);
        }
        // Maintain the required auxiliary connections, but never import remote clipboard data.
        for (auto* socket : {&selection, &input}) {
            socket->service();
            bool readable = FD_ISSET(socket->fd, &read);
            while (socket->read(buffer.data(), int(buffer.size()), readable)) readable = false;
        }
        bool dirty = epoch != surface.config.config_epoch;
        if (surface.config.tile_transport == WD_TILE_TCP) {
            dirty |= tcpDirty;
            tcpDirty = false;
            return dirty;
        }
        if (FD_ISSET(udp.fd, &read)) {
            for (int i = 0; i < 256; ++i) {
                int n = recv(udp.fd, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0);
                if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) break;
                if (n < 0) throw std::runtime_error("UDP receive failed");
                ++datagrams;
                if (security.keys) n = openPacket(paths[0], n, WD_SECURITY_UDP_TILE);
                if (n && surface.packet(security.keys ? plain.data() : buffer.data(), n)) dirty = receivedTile = true;
            }
        }
        auto now = GetTickCount64();
        if (now >= nextRepair) {
            nextRepair = now + std::max<unsigned>(100, surface.config.retransmit_request_interval_ms);
            auto data = surface.repairs();
            if (!data.empty()) control.frame(WD_MSG_TILE_REPAIR_REQUEST, data.data(), uint32_t(data.size()));
        }
        return dirty;
    }
};
} // namespace waydisplay
