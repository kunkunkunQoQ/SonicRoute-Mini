#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

#include "sr_audio/dsp.hpp"

namespace sr::audio::rt {

// Single 64-bit atomic parameter word (zero-lock control -> RT render handoff):
//   bits  0..15 : gain_q14    (0..65535 -> 0.0 .. ~3.99994; 16384 == exact 1.0)
//   bit   16    : muted       (0/1)
//   bits 17..31 : lead_frames (0..32767)
//   bits 32..63 : seq         (monotonic 32-bit update sequence)
class RtParamBlock {
public:
    static constexpr float    kGainScale     = 16384.0f;
    static constexpr float    kInvGainScale  = 1.0f / 16384.0f;
    static constexpr float    kMaxGain       = 65535.0f / 16384.0f;
    static constexpr uint16_t kMaxLeadFrames = 0x7FFFu;

    struct Snapshot {
        float    gain        = 1.0f;
        bool     muted       = false;
        uint16_t lead_frames = 0u;
        uint32_t seq         = 0u;

        float EffectiveGain() const noexcept {
            return muted ? 0.0f : gain;
        }
    };

    RtParamBlock() noexcept = default;
    RtParamBlock(float gain, bool muted, uint16_t lead_frames = 0u) noexcept
        : packed_(Pack(gain, muted, lead_frames, 1u)) {}

    static uint16_t EncodeGainQ14(float gain) noexcept {
        if (!(gain > 0.0f)) {
            return 0u;
        }
        if (gain >= kMaxGain) {
            return 65535u;
        }
        const uint32_t q = static_cast<uint32_t>(gain * kGainScale + 0.5f);
        return (q > 65535u) ? 65535u : static_cast<uint16_t>(q);
    }

    static float DecodeGainQ14(uint16_t q14) noexcept {
        return static_cast<float>(q14) * kInvGainScale;
    }

    static uint64_t Pack(float gain, bool muted, uint16_t lead_frames, uint32_t seq) noexcept {
        const uint64_t g = static_cast<uint64_t>(EncodeGainQ14(gain));
        const uint64_t m = muted ? 1ULL : 0ULL;
        const uint64_t l = static_cast<uint64_t>(lead_frames & kMaxLeadFrames);
        const uint64_t s = static_cast<uint64_t>(seq);
        return g | (m << 16u) | (l << 17u) | (s << 32u);
    }

    static Snapshot Unpack(uint64_t word) noexcept {
        Snapshot out{};
        out.gain        = DecodeGainQ14(static_cast<uint16_t>(word & 0xFFFFULL));
        out.muted       = ((word >> 16u) & 1ULL) != 0ULL;
        out.lead_frames = static_cast<uint16_t>((word >> 17u) & 0x7FFFULL);
        out.seq         = static_cast<uint32_t>(word >> 32u);
        return out;
    }

    // RT-safe single atomic load
    Snapshot Load() const noexcept {
        return Unpack(packed_.load(std::memory_order_acquire));
    }

    uint64_t LoadRaw() const noexcept {
        return packed_.load(std::memory_order_acquire);
    }

    void Store(float gain, bool muted, uint16_t lead_frames) noexcept {
        uint64_t cur = packed_.load(std::memory_order_relaxed);
        for (;;) {
            const uint32_t next_seq = static_cast<uint32_t>(cur >> 32u) + 1u;
            const uint64_t desired  = Pack(gain, muted, lead_frames, next_seq);
            if (packed_.compare_exchange_weak(cur, desired, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void UpdateGainMute(float gain, bool muted) noexcept {
        uint64_t cur = packed_.load(std::memory_order_relaxed);
        for (;;) {
            const uint16_t lead     = static_cast<uint16_t>((cur >> 17u) & 0x7FFFULL);
            const uint32_t next_seq = static_cast<uint32_t>(cur >> 32u) + 1u;
            const uint64_t desired  = Pack(gain, muted, lead, next_seq);
            if (packed_.compare_exchange_weak(cur, desired, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void UpdateLeadFrames(uint16_t lead_frames) noexcept {
        uint64_t cur = packed_.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t gm_bits  = cur & 0x1FFFFULL;
            const uint64_t l_bits   = static_cast<uint64_t>(lead_frames & kMaxLeadFrames) << 17u;
            const uint64_t next_seq = static_cast<uint64_t>(static_cast<uint32_t>(cur >> 32u) + 1u) << 32u;
            const uint64_t desired  = gm_bits | l_bits | next_seq;
            if (packed_.compare_exchange_weak(cur, desired, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

private:
    alignas(64) std::atomic<uint64_t> packed_{Pack(1.0f, false, 0u, 0u)};
};

// 5 ms linear de-zipper ramp at output sample rate, seamlessly paired with SIMD ApplyGainSoftLimit.
class DezipperRamp {
public:
    DezipperRamp() noexcept = default;

    void Configure(uint32_t sample_rate_hz, float initial_gain = 1.0f, float ramp_ms = 5.0f) noexcept {
        if (sample_rate_hz < 8000u) {
            sample_rate_hz = 48000u;
        }
        if (!(ramp_ms > 0.0f)) {
            ramp_ms = 5.0f;
        }
        const float raw_frames = (static_cast<float>(sample_rate_hz) * ramp_ms) * 0.001f;
        ramp_frames_           = (raw_frames < 1.0f) ? 1u : static_cast<uint32_t>(raw_frames + 0.5f);
        Reset(initial_gain);
    }

    void Reset(float gain) noexcept {
        if (!(gain > 0.0f)) {
            gain = 0.0f;
        } else if (gain > 4.0f) {
            gain = 4.0f;
        }
        current_          = gain;
        target_           = gain;
        step_             = 0.0f;
        remaining_frames_ = 0u;
    }

    void SetTarget(float target_gain) noexcept {
        if (!(target_gain > 0.0f)) {
            target_gain = 0.0f;
        } else if (target_gain > 4.0f) {
            target_gain = 4.0f;
        }
        if (std::fabs(target_gain - target_) <= 1.0e-6f) {
            return;
        }
        target_ = target_gain;
        if (std::fabs(target_ - current_) <= 1.0e-6f) {
            current_          = target_;
            step_             = 0.0f;
            remaining_frames_ = 0u;
            return;
        }
        remaining_frames_ = ramp_frames_;
        step_             = (target_ - current_) / static_cast<float>(remaining_frames_);
    }

    bool IsRamping() const noexcept { return remaining_frames_ > 0u; }
    float Current() const noexcept { return current_; }
    float Target() const noexcept { return target_; }
    uint32_t RampFrames() const noexcept { return ramp_frames_; }

    float NextFrameGain() noexcept {
        if (remaining_frames_ == 0u) {
            return current_;
        }
        current_ += step_;
        --remaining_frames_;
        if (remaining_frames_ == 0u) {
            current_ = target_;
            step_    = 0.0f;
        }
        return current_;
    }

    // RT-safe: zero allocations, uses full SIMD ApplyGainSoftLimit on steady-state portion.
    void ApplyToStereo(const float* src, float* dst, uint32_t frame_count) noexcept {
        if (!src || !dst || frame_count == 0u) {
            return;
        }
        if (remaining_frames_ == 0u) {
            dsp::ApplyGainSoftLimit(src, dst, frame_count * 2u, current_);
            return;
        }

        const uint32_t ramp_n = (frame_count < remaining_frames_) ? frame_count : remaining_frames_;
        for (uint32_t i = 0; i < ramp_n; ++i) {
            const float g = NextFrameGain();
            dsp::ApplyGainSoftLimitScalar(src + static_cast<size_t>(i) * 2u,
                                          dst + static_cast<size_t>(i) * 2u,
                                          2u,
                                          g);
        }

        if (ramp_n < frame_count) {
            dsp::ApplyGainSoftLimit(src + static_cast<size_t>(ramp_n) * 2u,
                                    dst + static_cast<size_t>(ramp_n) * 2u,
                                    (frame_count - ramp_n) * 2u,
                                    current_);
        }
    }

private:
    uint32_t ramp_frames_      = 240u; // 5 ms @ 48 kHz
    uint32_t remaining_frames_ = 0u;
    float    current_          = 1.0f;
    float    target_           = 1.0f;
    float    step_             = 0.0f;
};

} // namespace sr::audio::rt
