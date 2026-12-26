#pragma once

#include "waydisplay/wd_protocol.h"

#include <cstdint>

namespace waydisplay {

enum class ClientAudioMode : uint8_t { Auto, On, Disabled };

struct ClientAudioPlayback;

struct ClientAudioClockStatus {
    uint64_t queued_ms       = 0;
    uint64_t playhead_lag_ms = 0;
    uint64_t output_rebases  = 0;
};

bool        client_audio_playback_create(ClientAudioPlayback** out_playback, bool performance_trace = false);
void        client_audio_playback_destroy(ClientAudioPlayback* playback);
bool        client_audio_playback_available();
const char* client_audio_playback_backend_name();

bool    client_audio_playback_configure(ClientAudioPlayback* playback, const wd_audio_config_payload& config, uint16_t target_latency_ms);
bool    client_audio_playback_handle_packet(ClientAudioPlayback* playback, const uint8_t* payload, uint32_t payload_size,
                                         uint64_t queue_age_ns);
void    client_audio_playback_reset(ClientAudioPlayback* playback);
bool    client_audio_playback_is_configured(ClientAudioPlayback* playback);
bool    client_audio_playback_is_playing(ClientAudioPlayback* playback);
bool    client_audio_playback_video_gate(ClientAudioPlayback* playback, uint64_t now_ns, uint32_t* hold_age_ms, bool* timed_out);
uint8_t client_audio_playback_state(ClientAudioPlayback* playback);
bool    client_audio_playback_playhead_samples(ClientAudioPlayback* playback, uint64_t* playhead_samples);
ClientAudioClockStatus client_audio_playback_clock_status(ClientAudioPlayback* playback);
uint64_t               client_audio_playback_underflows(ClientAudioPlayback* playback);
uint64_t               client_audio_playback_late_drops(ClientAudioPlayback* playback);
uint64_t               client_audio_playback_discontinuities(ClientAudioPlayback* playback);

} // namespace waydisplay
