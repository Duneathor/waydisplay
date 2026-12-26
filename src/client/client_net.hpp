#pragma once

#include "waydisplay/wd_endpoint.h"
#include "client_state.hpp"

#include <cstdint>
#include <netinet/in.h>

struct wd_tcp_message;

namespace waydisplay {

// Shared negotiation helpers. Caller supplies the authenticated SERVER_CONFIG
// in state.config before applying it. No socket operations.
wd_client_hello_payload client_build_control_hello(ClientState& state);
bool                    client_apply_negotiated_config(ClientState& state, const wd_client_hello_payload& hello);

// Borrowed established control frame; caller validates direction, phase and session.
bool client_dispatch_established_control(ClientState& state, const wd_tcp_message& message);

bool client_connect(ClientState& state, const char* server_host, uint16_t tcp_port, uint16_t client_udp_port,
                    const ClientStreamConfig& stream_config, uint16_t desired_width, uint16_t desired_height);

void client_disconnect(ClientState& state);
#if WD_SECURITY_BACKEND_BUILT
bool client_open_secure_tile(ClientState& state, int fd, const wd_endpoint& source, uint8_t* wire, size_t bytes, const uint8_t*& plaintext,
                             size_t& plaintext_size);
#endif

bool client_start_network_worker(ClientState& state);

bool client_send_keyboard_key(ClientState& state, uint16_t evdev_key_code, bool pressed);
bool client_send_pointer_event(ClientState& state, const wd_pointer_event_payload& event);
bool client_file_step(ClientState& state, const void* data, uint32_t size);
bool client_send_clipboard_png(ClientState& state, const char* data, size_t size);
bool client_send_clipboard_text(ClientState& state, const char* text);
bool client_send_primary_text(ClientState& state, const char* text);
bool client_send_clipboard_paste(ClientState& state);
bool client_send_primary_paste(ClientState& state, const wd_pointer_event_payload& pointer);
bool client_request_server_selections(ClientState& state);
bool client_send_display_resize(ClientState& state, uint16_t width, uint16_t height);
bool client_send_launch_command(ClientState& state, const char* command);
bool client_send_config_applied(ClientState& state, uint8_t session_id, uint64_t config_epoch);

void client_promote_deferred_summary_retransmits(ClientState& state);
bool client_flush_retransmit_requests(ClientState& state);
bool client_send_stats(ClientState& state, const wd_client_stats_payload& stats);
bool client_send_video_feedback(ClientState& state, uint32_t flags, uint16_t decode_queue_depth, uint16_t decode_queue_capacity);
void client_reap_async_sends(ClientState& state);
void client_reap_async_udp_receives(ClientState& state);
bool client_reconfigure_udp_transport_locked(ClientState& state, const wd_server_config_payload& config);

} // namespace waydisplay
