#pragma once

#include <cstdint>
#include "waydisplay/wd_tcp_queue_sink.h"

namespace waydisplay {

struct ClientAsyncTcpSender;
void client_async_tcp_sender_perf_snapshot(ClientAsyncTcpSender* owner, bool begin);

enum class ClientAsyncTcpSendResult : uint8_t {
    Queued,
    Backpressure,
    Failed,
};

struct ClientAsyncTcpSenderStats {
    uint64_t queued            = 0;
    uint64_t completed         = 0;
    uint64_t failed            = 0;
    uint64_t overflows         = 0;
    uint64_t partial_resubmits = 0;
    uint64_t coalesced         = 0;
    uint64_t inflight_max      = 0;
    uint64_t inflight          = 0;
    uint64_t pending_bytes     = 0;
    uint64_t secure_accepted   = 0;
    bool     fatal             = false;
};

// Secure queue-only owner; producers pass fd=-1. Drain on network owner thread.
ClientAsyncTcpSender* client_async_tcp_sender_create_secure(uint64_t generation, uint64_t max_pending_bytes);
int client_async_tcp_sender_drain_secure(ClientAsyncTcpSender* sender, uint64_t generation,
                                        wd_tcp_queue_sink_fn sink, void* context, uint64_t now);
ClientAsyncTcpSender*     client_async_tcp_sender_create(uint32_t entries, uint64_t max_pending_bytes);
ClientAsyncTcpSenderStats client_async_tcp_sender_destroy(ClientAsyncTcpSender* sender);

bool client_async_tcp_sender_ring_active(ClientAsyncTcpSender* sender);
void client_async_tcp_sender_reap(ClientAsyncTcpSender* sender);

ClientAsyncTcpSendResult client_async_tcp_try_send_message(ClientAsyncTcpSender* sender, int fd, uint16_t message_type,
                                                            const void* payload, uint32_t payload_size);
bool client_async_tcp_send_message(ClientAsyncTcpSender* sender, int fd, uint16_t message_type, const void* payload,
                                   uint32_t payload_size);

ClientAsyncTcpSenderStats client_async_tcp_sender_stats(ClientAsyncTcpSender* sender);
uint64_t                  client_async_tcp_sender_take_inflight_max(ClientAsyncTcpSender* sender);

} // namespace waydisplay
