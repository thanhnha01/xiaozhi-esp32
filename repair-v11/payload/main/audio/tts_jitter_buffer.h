#ifndef TTS_JITTER_BUFFER_H
#define TTS_JITTER_BUFFER_H

#include <algorithm>
#include <cstddef>
#include <cstdint>

// Called under AudioService::audio_queue_mutex_. No device-specific dependencies,
// allocations or sleeps: the decoder task waits on its existing condition variable.
class TtsJitterBuffer {
public:
    static constexpr uint32_t kInitialMs = 600;
    static constexpr uint32_t kMaximumMs = 960;
    static constexpr uint32_t kStepMs = 120;

    void Begin(uint32_t frame_ms) {
        Reset();
        active_ = waiting_ = true;
        frame_ms_ = std::clamp<uint32_t>(frame_ms, 5U, 120U);
        target_ms_ = kInitialMs;
    }
    void Reset() { *this = TtsJitterBuffer{}; }
    bool Active() const { return active_; }
    uint32_t TargetMs() const { return target_ms_; }
    uint32_t Rebuffers() const { return rebuffers_; }
    uint32_t MaxRxGapMs() const { return max_rx_gap_ms_; }
    uint32_t Received() const { return received_; }

    void OnPacket(int64_t now_us) {
        if (!active_) return;
        if (received_ && now_us > last_rx_us_) {
            max_rx_gap_ms_ = std::max(max_rx_gap_ms_,
                static_cast<uint32_t>((now_us - last_rx_us_) / 1000));
        }
        ++received_;
        last_rx_us_ = now_us;
        if (waiting_ && !deadline_us_) {
            deadline_us_ = now_us + int64_t(target_ms_) * 1000;
        }
    }

    // While the stream is still open, start collecting again after starvation.
    // The deadline begins at the next packet, not at the start of a silent gap.
    void OnDrained() {
        if (!active_ || waiting_) return;
        ++rebuffers_;
        target_ms_ = std::min(kMaximumMs, target_ms_ + kStepMs);
        waiting_ = true;
        deadline_us_ = 0;
    }

    // Return a bounded wait. End() always releases short final utterances.
    int64_t WaitUs(int64_t now_us, size_t queued_packets) {
        if (!active_ || !waiting_ || queued_packets == 0) return 0;
        if (!deadline_us_) deadline_us_ = now_us + int64_t(target_ms_) * 1000;
        if (queued_packets * frame_ms_ >= target_ms_ || now_us >= deadline_us_) {
            waiting_ = false;
            deadline_us_ = 0;
            return 0;
        }
        return deadline_us_ - now_us;
    }

    void End() {
        active_ = waiting_ = false;
        deadline_us_ = 0;
    }

private:
    bool active_ = false;
    bool waiting_ = false;
    uint32_t frame_ms_ = 60;
    uint32_t target_ms_ = kInitialMs;
    uint32_t rebuffers_ = 0;
    uint32_t max_rx_gap_ms_ = 0;
    uint32_t received_ = 0;
    int64_t deadline_us_ = 0;
    int64_t last_rx_us_ = 0;
};

#endif
