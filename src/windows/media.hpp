#pragma once

#include "transport.hpp"
#include "waydisplay/wd_selection.h"
#include <SDL3/SDL.h>
#include <opus.h>
#include <cstdio>
#include <string>

namespace waydisplay {

class Playback {
    OpusDecoder* decoder = nullptr;
    SDL_AudioStream* stream = nullptr;
    wd_audio_config_payload format{};
    uint64_t sequence = 0;
    bool started = false;

    void reset() {
        if (decoder) opus_decoder_ctl(decoder, OPUS_RESET_STATE);
        if (stream) SDL_ClearAudioStream(stream);
        sequence = 0;
    }

  public:
    ~Playback() {
        if (stream) SDL_DestroyAudioStream(stream);
        if (decoder) opus_decoder_destroy(decoder);
    }

    // Open the device before offering Opus. A machine without a playback
    // endpoint can still run the viewer and will consume no audio bandwidth.
    bool open() {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return false;
        SDL_AudioSpec spec{SDL_AUDIO_S16, WD_AUDIO_CHANNELS_MAX, WD_AUDIO_SAMPLE_RATE_DEFAULT};
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        return stream != nullptr;
    }

    void configure(const wd_audio_config_payload& a, uint32_t size, const wd_server_config_payload& c) {
        require(stream && wd_audio_config_payload_is_valid(&a, size) && a.session_id == c.session_id &&
                a.connection_token == c.connection_token && a.media_clock_id == c.media_clock_id &&
                a.audio_epoch >= format.audio_epoch && a.channels == c.audio_channels &&
                a.frame_samples == c.audio_frame_samples, "Invalid audio configuration");
        reset();
        if (decoder) opus_decoder_destroy(decoder);
        int error = 0;
        decoder = opus_decoder_create(a.sample_rate, a.channels, &error);
        require(decoder && error == OPUS_OK, "Opus decoder initialization failed");
        SDL_AudioSpec spec{SDL_AUDIO_S16, a.channels, int(a.sample_rate)};
        require(SDL_SetAudioStreamFormat(stream, &spec, nullptr), "Cannot configure audio playback");
        format = a;
        std::printf("Audio configured: Opus %u Hz, %u channels\n", unsigned(a.sample_rate), unsigned(a.channels));
    }

    void packet(const wd_audio_packet_payload_header& h, const uint8_t* bytes, uint32_t size,
                wd_client_stats_payload& stats) {
        require(decoder && wd_audio_packet_payload_size_is_valid(&h, size) &&
                h.session_id == format.session_id && h.connection_token == format.connection_token &&
                h.media_clock_id == format.media_clock_id && h.audio_epoch == format.audio_epoch,
                "Invalid audio packet");
        if (h.flags & WD_AUDIO_PACKET_END_OF_STREAM) return reset();
        require(h.duration_samples == format.frame_samples, "Unexpected Opus frame duration");
        if (h.sequence <= sequence) return;
        if ((sequence && h.sequence != sequence + 1) || (h.flags & WD_AUDIO_PACKET_DISCONTINUITY)) {
            ++stats.audio_discontinuities;
            reset();
        }
        sequence = h.sequence;
        ++stats.audio_packets_rx;
        stats.audio_bytes_rx += h.data_size;
        opus_int16 pcm[2880 * WD_AUDIO_CHANNELS_MAX];
        int samples = opus_decode(decoder, bytes, h.data_size, pcm, h.duration_samples, 0);
        if (samples != h.duration_samples) {
            ++stats.audio_decode_failed;
            reset();
            return;
        }
        const int stride = int(sizeof(opus_int16)) * format.channels;
        if (SDL_GetAudioStreamQueued(stream) + samples * stride > int(format.sample_rate / 10) * stride) {
            SDL_ClearAudioStream(stream);
            ++stats.audio_late_drops;
        }
        require(SDL_PutAudioStreamData(stream, pcm, samples * stride), "Cannot queue Opus audio");
        if (!started) {
            require(SDL_ResumeAudioStreamDevice(stream), "Cannot start audio playback");
            started = true;
            std::puts("Playing first Opus audio packet");
            std::fflush(stdout);
        }
    }
};

// Use the registered Windows PNG format alongside Unicode text. Do not
// enumerate file drops, bitmap handles or application-private formats.
class Clipboard {
    UINT png = RegisterClipboardFormatW(L"PNG");
    DWORD sequence = GetClipboardSequenceNumber();
    struct Guard {
        bool acquired;
        explicit Guard(HWND owner) : acquired(OpenClipboard(owner) != FALSE) {}
        ~Guard() { if (acquired) CloseClipboard(); }
    };
    std::vector<uint8_t> incoming;
    UINT format = 0;

  public:
    HWND owner = nullptr;
    bool enabled = false;

    void receive(const uint8_t* data, uint32_t size, const wd_server_config_payload& c) {
        if (!enabled) return;
        wd_selection_text_view v{};
        require(wd_selection_payload_decode(data, size, c.session_id, c.connection_token, &v),
                "Invalid remote clipboard data");
        if (v.mime_type == WD_SELECTION_MIME_PNG) {
            incoming.assign(v.data, v.data + v.size);
            format = png;
        } else {
            int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(v.data),
                                            int(v.size), nullptr, 0);
            if (v.size && !count) return;
            incoming.assign((size_t(count) + 1) * sizeof(wchar_t), 0);
            if (count) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(v.data),
                                           int(v.size), reinterpret_cast<wchar_t*>(incoming.data()), count);
            format = CF_UNICODETEXT;
        }
    }

    bool sync(Socket& channel, const wd_server_config_payload& c, bool paste = false) {
        if (!enabled || !owner) return false;
        DWORD current = GetClipboardSequenceNumber();
        if (!format && !paste && current == sequence) return false;
        if (!format && GetClipboardOwner() == owner) {
            sequence = current;
            return paste;
        }
        Guard guard(owner);
        if (!guard.acquired) return false; // another process owns it, retry next pass
        if (format) {
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, incoming.size());
            auto* dst = mem ? GlobalLock(mem) : nullptr;
            if (!dst) {
                if (mem) GlobalFree(mem);
                return false;
            }
            std::memcpy(dst, incoming.data(), incoming.size());
            GlobalUnlock(mem);
            if (!EmptyClipboard() || !SetClipboardData(format, mem)) {
                GlobalFree(mem);
                return false;
            }
            format = 0;
            incoming.clear();
            sequence = GetClipboardSequenceNumber();
            return paste;
        }
        const bool image = png && IsClipboardFormatAvailable(png);
        auto mem = GetClipboardData(image ? png : CF_UNICODETEXT);
        sequence = current;
        if (!mem) return false;
        size_t bytes = GlobalSize(mem);
        if (!bytes || bytes > (WD_SELECTION_MAX_TEXT_BYTES + 1) * sizeof(wchar_t)) return false;
        const auto* src = static_cast<const uint8_t*>(GlobalLock(mem));
        if (!src) return false;
        std::vector<uint8_t> local;
        if (image) {
            // GlobalSize may include allocator padding after the PNG end marker.
            while (bytes && src[bytes - 1] == 0) --bytes;
            if (wd_selection_is_png(src, bytes)) local.assign(src, src + bytes);
        } else {
            auto text = reinterpret_cast<const wchar_t*>(src);
            size_t count = 0;
            while (count < bytes / sizeof(wchar_t) && text[count]) ++count;
            if (count < bytes / sizeof(wchar_t)) {
                int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, int(count), nullptr, 0, nullptr, nullptr);
                if (length > 0 && unsigned(length) <= WD_SELECTION_MAX_TEXT_BYTES) {
                    local.resize(length);
                    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, int(count),
                                        reinterpret_cast<char*>(local.data()), length, nullptr, nullptr);
                }
            }
        }
        GlobalUnlock(mem);
        if (local.empty()) return false;
        std::vector<uint8_t> packet(sizeof(wd_selection_payload_header) + local.size());
        uint32_t length = 0;
        if (!wd_selection_payload_encode(c.session_id, c.connection_token, image ? WD_SELECTION_MIME_PNG : WD_SELECTION_MIME_TEXT_UTF8,
                                         local.data(), uint32_t(local.size()), packet.data(), packet.size(), &length)) return false;
        channel.frame(WD_MSG_CLIPBOARD_SET, packet.data(), length);
        return true;
    }
};
} // namespace waydisplay
