#pragma once

#include "waydisplay/wd_buffer.h"
#include "waydisplay/wd_tcp_queue_sink.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_async_tcp_sender;
struct wd_async_tcp_message;

/* A prepared message owns its complete TCP wire buffer. Caller fills the
 * payload, then either discards it or transfers ownership to the sender.
 * send_prepared consumes it on BOTH success and failure; never access the
 * payload after the call. No borrowed pointers survive io_uring completion. */
struct wd_async_tcp_message* wd_async_tcp_prepare_message(uint16_t message_type, uint32_t payload_size, void** out_payload);
void                         wd_async_tcp_discard_prepared_message(struct wd_async_tcp_message* msg);
bool wd_async_tcp_send_prepared_message(struct wd_async_tcp_sender* sender, int fd, struct wd_async_tcp_message* msg);

typedef void (*wd_async_tcp_complete_fn)(void* user_data, bool success);

/*
 * Queue a protocol payload composed of a copied prefix and a retained slice of
 * shared storage. The sender takes its own reference on payload for the entire
 * queued/in-flight lifetime; the caller may release its reference immediately
 * after this function returns. No payload bytes are copied.
 */
bool wd_async_tcp_send_owned_message(struct wd_async_tcp_sender* sender, int fd, uint16_t message_type, const void* prefix,
                                     uint32_t prefix_size, struct wd_buffer* payload, size_t payload_offset, uint32_t payload_size);
bool wd_async_tcp_send_owned_message_ex(struct wd_async_tcp_sender* sender, int fd, uint16_t message_type, const void* prefix,
                                        uint32_t prefix_size, struct wd_buffer* payload, size_t payload_offset, uint32_t payload_size,
                                        wd_async_tcp_complete_fn complete, void* user_data);

/* Secure queue-only owner: use fd=-1 for producers; no raw socket or ring.
 * The owner retires completion-bearing frames after TLS output drains. */
bool wd_async_tcp_sender_create_secure(struct wd_async_tcp_sender** out_sender, uint64_t generation);
int  wd_async_tcp_sender_drain_secure(struct wd_async_tcp_sender* sender, uint64_t generation, wd_tcp_queue_sink_fn sink, void* context,
                                      uint64_t now);
void wd_async_tcp_sender_set_secure_wake(struct wd_async_tcp_sender* sender, int fd);
/* The caller has verified that this generation's submitted frame was fully
 * consumed by TLS and its ciphertext accepted by the socket. */
void wd_async_tcp_sender_secure_finish(struct wd_async_tcp_sender* sender, uint64_t generation);
struct wd_video_frame_payload_header;
typedef int (*wd_tcp_video_sink_fn)(void* context, const struct wd_video_frame_payload_header* header, struct wd_buffer* packet,
                                    size_t offset, uint64_t now);
int      wd_async_tcp_sender_drain_secure_video(struct wd_async_tcp_sender* sender, uint64_t generation, wd_tcp_video_sink_fn sink,
                                                void* context, uint64_t now);
bool     wd_async_tcp_sender_is_secure(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_secure_accepted(const struct wd_async_tcp_sender* sender);
bool     wd_async_tcp_sender_create(struct wd_async_tcp_sender** out_sender, uint32_t entries);
/* True only while the actual io_uring backend remains active. */
void wd_async_tcp_sender_perf_snapshot(const struct wd_async_tcp_sender* sender, bool begin);
bool wd_async_tcp_sender_ring_active(const struct wd_async_tcp_sender* sender);
void wd_async_tcp_sender_destroy(struct wd_async_tcp_sender* sender);

void wd_async_tcp_sender_reap(struct wd_async_tcp_sender* sender);
void wd_async_tcp_sender_reap_up_to(struct wd_async_tcp_sender* sender, uint32_t max_completions);

bool wd_async_tcp_send_message(struct wd_async_tcp_sender* sender, int fd, uint16_t message_type, const void* payload,
                               uint32_t payload_size);
bool wd_async_tcp_send_message_ex(struct wd_async_tcp_sender* sender, int fd, uint16_t message_type, const void* payload,
                                  uint32_t payload_size, wd_async_tcp_complete_fn complete, void* user_data);

bool     wd_async_tcp_sender_has_message_type(const struct wd_async_tcp_sender* sender, uint16_t message_type);
bool     wd_async_tcp_sender_can_queue(const struct wd_async_tcp_sender* sender, uint32_t payload_size);
uint32_t wd_async_tcp_sender_drop_message_type(struct wd_async_tcp_sender* sender, uint16_t message_type);
void     wd_async_tcp_sender_set_max_pending_bytes(struct wd_async_tcp_sender* sender, uint64_t max_pending_bytes);

uint64_t wd_async_tcp_sender_inflight(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_pending_bytes(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_queued(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_completed(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_failed(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_overflows(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_transport_failures(const struct wd_async_tcp_sender* sender);
int      wd_async_tcp_sender_last_transport_result(const struct wd_async_tcp_sender* sender);
int      wd_async_tcp_sender_last_transport_fd(const struct wd_async_tcp_sender* sender);
bool     wd_async_tcp_sender_last_transport_matches_fd(const struct wd_async_tcp_sender* sender, int fd);
uint16_t wd_async_tcp_sender_last_transport_message_type(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_partial_resubmits(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_inflight_max(const struct wd_async_tcp_sender* sender);
uint64_t wd_async_tcp_sender_take_inflight_max(struct wd_async_tcp_sender* sender);

#ifdef __cplusplus
}
#endif
