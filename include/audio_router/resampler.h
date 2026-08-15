#pragma once
// Small linear resampler + channel up/down-mixer used when the loopback
// capture format (e.g. 48000 Hz / 2ch) doesn't match what the virtual
// cable device accepts (e.g. 44100 Hz / 2ch, or a mono cable). Linear
// interpolation is not audiophile-grade, but for a loopback utility it is
// inaudible at typical sample-rate ratios and costs almost nothing on the
// audio thread -- no allocations, no locks.

#include "common.h"
#include <vector>
#include <algorithm>
#include <cstdint>

namespace audio_router {

class Resampler {
public:
    Resampler(const AudioFormat& in_fmt, const AudioFormat& out_fmt)
        : in_(in_fmt), out_(out_fmt),
          ratio_(static_cast<double>(in_fmt.sample_rate) / out_fmt.sample_rate) {}

    const AudioFormat& input_format() const { return in_; }
    const AudioFormat& output_format() const { return out_; }
    bool passthrough() const { return in_ == out_; }

    // Converts `in_frames` frames of interleaved input (in_.channels per
    // frame) into `out` (out_.channels per frame). `out` must have room for
    // at least estimate_output_frames(in_frames) frames. Returns frames
    // actually written. Maintains fractional phase across calls so a
    // continuous stream resamples cleanly across chunk boundaries.
    size_t process(const float* in, size_t in_frames, float* out, size_t out_capacity_frames) {
        if (passthrough()) {
            const size_t n = std::min(in_frames, out_capacity_frames);
            std::copy(in, in + n * in_.channels, out);
            return n;
        }

        // Stage 1: channel remap into a scratch buffer at input sample rate.
        remap_scratch_.resize(in_frames * out_.channels);
        remap_channels(in, in_frames, in_.channels, remap_scratch_.data(), out_.channels);

        // Stage 2: linear-interpolated sample rate conversion.
        size_t written = 0;
        while (written < out_capacity_frames) {
            const double src_pos = phase_;
            const size_t i0 = static_cast<size_t>(src_pos);
            if (i0 + 1 >= in_frames + carried_frames_available()) break; // need more input

            const double frac = src_pos - static_cast<double>(i0);
            for (uint16_t c = 0; c < out_.channels; ++c) {
                const float s0 = sample_at(i0, c);
                const float s1 = sample_at(i0 + 1, c);
                out[written * out_.channels + c] =
                    static_cast<float>(s0 + (s1 - s0) * frac);
            }
            ++written;
            phase_ += ratio_;
        }

        // Carry the small tail needed for interpolation continuity into the
        // next call, and rebase phase_ relative to the new buffer start.
        const size_t consumed_whole = static_cast<size_t>(phase_);
        const size_t carry = (consumed_whole < in_frames) ? 1 : 0; // keep last sample for next frac
        carry_.assign(remap_scratch_.end() - static_cast<long>(carry * out_.channels),
                       remap_scratch_.end());
        phase_ -= static_cast<double>(consumed_whole);
        carried_ = carry;

        return written;
    }

    size_t estimate_output_frames(size_t in_frames) const {
        return static_cast<size_t>(in_frames / ratio_) + 2;
    }

private:
    size_t carried_frames_available() const { return carried_; }

    float sample_at(size_t frame_idx, uint16_t channel) const {
        if (frame_idx < carried_)
            return carry_[frame_idx * out_.channels + channel];
        const size_t idx = frame_idx - carried_;
        return remap_scratch_[idx * out_.channels + channel];
    }

    static void remap_channels(const float* in, size_t frames, uint16_t in_ch,
                                float* out, uint16_t out_ch) {
        if (in_ch == out_ch) {
            std::copy(in, in + frames * in_ch, out);
            return;
        }
        if (in_ch == 2 && out_ch == 1) {
            // downmix stereo -> mono
            for (size_t i = 0; i < frames; ++i)
                out[i] = 0.5f * (in[i * 2] + in[i * 2 + 1]);
            return;
        }
        if (in_ch == 1 && out_ch == 2) {
            // upmix mono -> stereo
            for (size_t i = 0; i < frames; ++i) {
                out[i * 2] = in[i];
                out[i * 2 + 1] = in[i];
            }
            return;
        }
        // Generic fallback: copy min(in_ch,out_ch) channels, zero the rest.
        for (size_t i = 0; i < frames; ++i) {
            uint16_t c = 0;
            for (; c < std::min(in_ch, out_ch); ++c)
                out[i * out_ch + c] = in[i * in_ch + c];
            for (; c < out_ch; ++c)
                out[i * out_ch + c] = 0.0f;
        }
    }

    AudioFormat in_;
    AudioFormat out_;
    double ratio_;
    double phase_ = 0.0;
    std::vector<float> remap_scratch_;
    std::vector<float> carry_;
    size_t carried_ = 0;
};

} // namespace audio_router
