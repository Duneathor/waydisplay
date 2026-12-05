#pragma once

#include <cstddef>
#include <cstdint>
#include <netinet/in.h>

namespace waydisplay {

struct ClientAsyncUdpReceiver;
void client_async_udp_receiver_perf_snapshot(ClientAsyncUdpReceiver* owner, bool begin);

struct ClientAsyncUdpReceiverStats {
    uint64_t posted            = 0;
    uint64_t retired           = 0;
    uint64_t completed         = 0;
    uint64_t failed            = 0;
    uint64_t submit_failed     = 0;
    uint64_t cancels           = 0;
    uint64_t inflight          = 0;
    uint64_t prepared          = 0;
    uint64_t inflight_max      = 0;
    uint64_t accounting_errors = 0;
    bool     fatal             = false;
};

using ClientAsyncUdpPacketHandler = bool (*)(void* userdata, const uint8_t* data, size_t size);

ClientAsyncUdpReceiver*    client_async_udp_receiver_create(int fd, uint32_t entries, size_t packet_size);

/* Source-aware receive for an unconnected IPv4 socket. The kernel source and
 * mutable datagram storage are borrowed through the callback only. Truncated
 * datagrams and invalid address metadata are discarded before dispatch. */
using ClientAsyncUdpDatagramHandler = bool (*)(void* userdata, int fd, const sockaddr_in& source,
                                                uint8_t* data, size_t size);
ClientAsyncUdpReceiver* client_async_udp_receiver_create_from(int fd, uint32_t entries, size_t packet_size);
bool client_async_udp_receiver_drain_from(ClientAsyncUdpReceiver* receiver, void* userdata,
                                          ClientAsyncUdpDatagramHandler handler, uint32_t max_packets);
void client_async_udp_receiver_destroy(ClientAsyncUdpReceiver* receiver, ClientAsyncUdpReceiverStats* final_stats = nullptr);
bool                       client_async_udp_receiver_ready(ClientAsyncUdpReceiver* receiver);
int                        client_async_udp_receiver_poll_fd(ClientAsyncUdpReceiver* receiver);

bool client_async_udp_receiver_drain(ClientAsyncUdpReceiver* receiver, void* userdata, ClientAsyncUdpPacketHandler handler,
                                     uint32_t max_packets);

ClientAsyncUdpReceiverStats client_async_udp_receiver_stats(ClientAsyncUdpReceiver* receiver);
uint64_t                    client_async_udp_receiver_take_inflight_max(ClientAsyncUdpReceiver* receiver);

} // namespace waydisplay
