#pragma once
// Single-producer / single-consumer lock-free ring buffer for interleaved
// float32 audio frames. The capture thread (WASAPI loopback callback pump,
// or the Core Audio tap IOProc) is the sole producer; the render thread
// (WASAPI render callback pump, or the AudioUnit render callback) is the
// sole consumer. No locks or syscalls on the audio thread -> no risk of
// priority inversion or glitches from a blocked capture/render callback.

#include <atomic>
#include <vector>
#include <cstring>
#include <algorithm>

namespace audio_router {

class RingBuffer {
public:
    // capacity_frames is rounded up to a power of two for cheap wraparound math.
    RingBuffer(size_t capacity_frames, uint16_t channels)
        : channels_(channels),
          capacity_(next_pow2(capacity_frames)),
          mask_(capacity_ - 1),
          buffer_(capacity_ * channels) {}

    uint16_t channels() const { return channels_; }
    size_t capacity_frames() const { return capacity_; }

    // Producer side. Returns number of frames actually written (may be less
    // than requested if the buffer is full -- caller should treat that as
    // an overrun and log/drop, never block).
    size_t write(const float* interleaved, size_t frames) {
        const size_t w = write_pos_.load(std::memory_order_relaxed);
        const size_t r = read_pos_.load(std::memory_order_acquire);
        const size_t free_frames = capacity_ - (w - r);
        const size_t n = std::min(frames, free_frames);
        for (size_t i = 0; i < n; ++i) {
            const size_t idx = (w + i) & mask_;
            std::memcpy(&buffer_[idx * channels_],
                        &interleaved[i * channels_],
                        channels_ * sizeof(float));
        }
        write_pos_.store(w + n, std::memory_order_release);
        return n;
    }

    // Consumer side. Returns number of frames actually read (may be less
    // than requested if underrun -- caller should pad remaining output
    // with silence, never block).
    size_t read(float* out_interleaved, size_t frames) {
        const size_t r = read_pos_.load(std::memory_order_relaxed);
        const size_t w = write_pos_.load(std::memory_order_acquire);
        const size_t available = w - r;
        const size_t n = std::min(frames, available);
        for (size_t i = 0; i < n; ++i) {
            const size_t idx = (r + i) & mask_;
            std::memcpy(&out_interleaved[i * channels_],
                        &buffer_[idx * channels_],
                        channels_ * sizeof(float));
        }
        read_pos_.store(r + n, std::memory_order_release);
        return n;
    }

    size_t frames_available() const {
        return write_pos_.load(std::memory_order_acquire) -
               read_pos_.load(std::memory_order_acquire);
    }

    void reset() {
        write_pos_.store(0, std::memory_order_relaxed);
        read_pos_.store(0, std::memory_order_relaxed);
    }

private:
    static size_t next_pow2(size_t v) {
        size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    uint16_t channels_;
    size_t capacity_;
    size_t mask_;
    std::vector<float> buffer_;
    std::atomic<size_t> write_pos_{0};
    std::atomic<size_t> read_pos_{0};
};

} // namespace audio_router
