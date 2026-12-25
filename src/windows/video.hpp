#pragma once

#include "software_decoder.hpp"
#include "video_packet_validation.h"
#include "video_transition.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace waydisplay {

// Only the viewer thread touches Winsock/TLS and SDL. A bounded FIFO keeps
// reference pictures in decode order. Only the newest decoded image waits.
class VideoWorker {
    using Clock = std::chrono::steady_clock;
    struct Job {
        wd_video_frame_payload_header header;
        uint64_t serial;
        Clock::time_point received;
        std::vector<uint8_t> data;
    };
    static constexpr size_t capacity = 5;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> queue;
    size_t queuedBytes = 0;
    bool stopping = false;
    uint64_t serial = 1, lastRx = 0;
    wd_client_video_phase phase = WD_CLIENT_VIDEO_PHASE_TILES;
    uint32_t feedback = 0;
    std::vector<uint32_t> latest;
    bool ready = false;
    std::thread worker;

    void clearLocked(uint32_t reason) {
        ++serial;
        queue.clear();
        queuedBytes = 0;
        ready = false;
        phase = WD_CLIENT_VIDEO_PHASE_AWAITING_KEYFRAME;
        decoded = lastRx = 0;
        feedback = reason;
    }

    void work() {
        SoftwareDecoder decoder;
        std::vector<uint32_t> pixels;
        uint64_t active = 0;
        for (;;) {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return stopping || !queue.empty(); });
            if (stopping) return;
            Job job = std::move(queue.front());
            queue.pop_front();
            queuedBytes -= job.data.size();
            lock.unlock();
            if (active != job.serial) {
                decoder.reset();
                active = job.serial;
            }
            bool ok = false;
            const auto start = Clock::now();
            try {
                ok = decoder.decode(job.header, job.data.data(), pixels);
            } catch (const std::bad_alloc&) {
                // Signal recovery through the same channel as a failed decode.
            }
            const auto end = Clock::now();
            lock.lock();
            if (serial != active) continue; // a resize, EOS or overload won the race
            if (!ok) {
                ++failures;
                clearLocked(WD_VIDEO_FEEDBACK_DECODE_FAILURE | WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME);
                continue;
            }
            if (ready) ++skipped;
            pixels.swap(latest);
            ready = true;
            decoded = job.header.frame_id;
            received = job.received;
            decodeUs = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
            ++count;
            totalUs += decodeUs;
        }
    }

    uint64_t count = 0, totalUs = 0, failures = 0, dropped = 0;
    uint64_t decoded = 0, skipped = 0, decodeUs = 0;
    Clock::time_point received{};

  public:
    struct Presentation {
        uint64_t id = 0, skipped = 0, decodeUs = 0;
        Clock::time_point received{};
    };

    ~VideoWorker() {
        if (worker.joinable()) {
            {
                std::lock_guard lock(mutex);
                stopping = true;
            }
            wake.notify_one();
            worker.join();
        }
    }

    void start() { worker = std::thread(&VideoWorker::work, this); }

    void reset() {
        std::lock_guard lock(mutex);
        clearLocked(0);
        phase = WD_CLIENT_VIDEO_PHASE_TILES;
    }

    void submit(const wd_video_frame_payload_header& h, const uint8_t* bytes) {
        const auto now = Clock::now();
        const bool key = (h.flags & WD_VIDEO_FRAME_KEYFRAME) != 0;
        std::unique_lock lock(mutex);
        if (queue.size() >= capacity || queuedBytes + h.data_size > WD_VIDEO_FRAME_MAX_PAYLOAD_BYTES) [[unlikely]] {
            dropped += queue.size();
            clearLocked(WD_VIDEO_FEEDBACK_DECODE_OVERLOAD | WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME);
        }
        if (key && lastRx && h.frame_id <= lastRx) clearLocked(0);
        const auto transition = wd_client_video_transition_decide(phase, false, h.flags & WD_VIDEO_FRAME_END_OF_STREAM,
                                                                 h.flags & WD_VIDEO_FRAME_RESIZE, key, h.data_size != 0);
        if (transition.reset_decoder) clearLocked(0);
        phase = transition.next_phase;
        if (!transition.accept_payload) {
            if (h.data_size) feedback |= WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME;
            return;
        }
        if (!key && h.frame_id <= lastRx) return;
        if (key) feedback = 0;
        const auto tag = serial;
        lastRx = h.frame_id;
        lock.unlock();
        Job job{h, tag, now, {bytes, bytes + h.data_size}};
        lock.lock();
        if (serial != tag) return;
        queuedBytes += h.data_size;
        queue.push_back(std::move(job));
        lock.unlock();
        wake.notify_one();
    }

    bool take(std::vector<uint32_t>& pixels, Presentation& info) {
        std::lock_guard lock(mutex);
        if (!ready) return false;
        pixels.swap(latest);
        info = {decoded, skipped, decodeUs, received};
        ready = false;
        return true;
    }

    void collect(wd_client_stats_payload& stats) {
        std::lock_guard lock(mutex);
        stats.video_frames_decoded = stats.video_decode_samples = count;
        stats.video_decode_sum_ns = totalUs * 1000;
        stats.video_last_frame_id_decoded = decoded;
        stats.video_decode_failed = failures;
        stats.video_decode_queue_drops = dropped;
        stats.video_decode_queue_depth = uint32_t(queue.size());
        stats.video_decode_queue_capacity = capacity;
        stats.video_decoder_phase = uint8_t(phase);
        stats.video_waiting_keyframe = phase == WD_CLIENT_VIDEO_PHASE_AWAITING_KEYFRAME;
        dropped = failures = totalUs = count = 0;
    }

    uint32_t takeFeedback() {
        std::lock_guard lock(mutex);
        auto flags = feedback;
        feedback = 0;
        return flags;
    }
};
} // namespace waydisplay
