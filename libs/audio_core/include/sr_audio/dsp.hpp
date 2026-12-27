#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace sr::audio::dsp {

struct DspCaps {
    bool has_sse2 = false;
    bool has_avx2 = false;
    bool has_fma  = false;
    bool has_neon = false;
};

DspCaps QueryDspCaps() noexcept;

// Exact mainline-compatible SIMD kernels (/O2 /Ot /fp:precise, NaN -> 0, ±Inf -> ±1, knee = 0.75f)
void SanitizeFloat(const float* src, float* dst, uint32_t count) noexcept;
void ApplyGainSoftLimit(const float* src, float* dst, uint32_t count, float gain) noexcept;
void Pcm16ToFloat(const int16_t* src, float* dst, uint32_t count) noexcept;
void FloatToPcm16(const float* src, int16_t* dst, uint32_t count) noexcept;
void StereoToSurround(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;

// Explicit scalar reference kernels (used for parity verification in unit tests)
void SanitizeFloatScalar(const float* src, float* dst, uint32_t count) noexcept;
void ApplyGainSoftLimitScalar(const float* src, float* dst, uint32_t count, float gain) noexcept;
void Pcm16ToFloatScalar(const int16_t* src, float* dst, uint32_t count) noexcept;
void FloatToPcm16Scalar(const float* src, int16_t* dst, uint32_t count) noexcept;

// Cache-line padded power-of-2 lock-free SPSC ring buffer (strictly zero-alloc, zero-lock)
template <typename T, size_t Capacity>
    requires (Capacity >= 2 && (Capacity & (Capacity - 1)) == 0 && std::is_trivially_copyable_v<T>)
class SpscRing {
public:
    static constexpr size_t kCapacity = Capacity;
    static constexpr size_t kMask     = Capacity - 1;

    SpscRing() noexcept = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    void Reset() noexcept {
        prod_.write_idx.store(0, std::memory_order_relaxed);
        prod_.read_idx_cache = 0;
        cons_.read_idx.store(0, std::memory_order_relaxed);
        cons_.write_idx_cache = 0;
    }

    // Producer thread ONLY
    bool TryPush(const T& item) noexcept {
        const uint32_t w      = prod_.write_idx.load(std::memory_order_relaxed);
        const uint32_t next_w = w + 1u;
        if (static_cast<uint32_t>(next_w - prod_.read_idx_cache) > static_cast<uint32_t>(Capacity)) {
            prod_.read_idx_cache = cons_.read_idx.load(std::memory_order_acquire);
            if (static_cast<uint32_t>(next_w - prod_.read_idx_cache) > static_cast<uint32_t>(Capacity)) {
                return false;
            }
        }
        slots_[w & kMask] = item;
        prod_.write_idx.store(next_w, std::memory_order_release);
        return true;
    }

    // Consumer thread ONLY
    bool TryPop(T& out) noexcept {
        const uint32_t r = cons_.read_idx.load(std::memory_order_relaxed);
        if (r == cons_.write_idx_cache) {
            cons_.write_idx_cache = prod_.write_idx.load(std::memory_order_acquire);
            if (r == cons_.write_idx_cache) {
                return false;
            }
        }
        out = slots_[r & kMask];
        cons_.read_idx.store(r + 1u, std::memory_order_release);
        return true;
    }

    // Consumer thread ONLY
    const T* Peek() noexcept {
        const uint32_t r = cons_.read_idx.load(std::memory_order_relaxed);
        if (r == cons_.write_idx_cache) {
            cons_.write_idx_cache = prod_.write_idx.load(std::memory_order_acquire);
            if (r == cons_.write_idx_cache) {
                return nullptr;
            }
        }
        return &slots_[r & kMask];
    }

    uint32_t ApproxCount() const noexcept {
        return prod_.write_idx.load(std::memory_order_acquire) -
               cons_.read_idx.load(std::memory_order_acquire);
    }

    bool Empty() const noexcept {
        return ApproxCount() == 0;
    }

private:
    struct alignas(64) ProducerState {
        std::atomic<uint32_t> write_idx{0};
        uint32_t              read_idx_cache{0};
    } prod_{};

    struct alignas(64) ConsumerState {
        std::atomic<uint32_t> read_idx{0};
        uint32_t              write_idx_cache{0};
    } cons_{};

    alignas(64) T slots_[Capacity]{};
};

// Zero-alloc polyphase Blackman-sinc stereo resampler (allocated once on setup, zero alloc in Process())
class StereoResampler {
public:
    static constexpr uint32_t kPhases     = 256u;
    static constexpr uint32_t kMaxTaps    = 64u;
    static constexpr uint32_t kHistoryCap = 8192u; // frames

    StereoResampler() noexcept;
    ~StereoResampler() noexcept;
    StereoResampler(const StereoResampler&) = delete;
    StereoResampler& operator=(const StereoResampler&) = delete;

    // Setup (control/init thread ONLY — pre-allocates fixed buffers & coefficient table once)
    bool Configure(uint32_t in_rate_hz, uint32_t out_rate_hz, uint32_t taps = 32u) noexcept;
    void Reset() noexcept;

    // RT thread ONLY (strictly zero heap allocation, zero locks)
    uint32_t PushInputFrames(const float* interleaved_stereo, uint32_t frame_count) noexcept;
    uint32_t ReadOutputFrames(float* out_interleaved_stereo, uint32_t max_out_frames, double rate_ratio_adjust = 1.0) noexcept;
    // Advances phase and consumes buffered input identically to ReadOutputFrames without running FIR convolution.
    uint32_t AdvanceMuted(uint32_t max_out_frames, double rate_ratio_adjust = 1.0) noexcept;
    uint32_t AvailableInputFrames() const noexcept { return buffered_frames_; }
    uint32_t InputSampleRateHz() const noexcept { return in_rate_hz_; }
    uint32_t Taps() const noexcept { return taps_; }

private:
    float*   coeffs_          = nullptr; // (kPhases + 1) * taps_ (extra phase=1.0 row for linear interpolation)
    float*   history_         = nullptr; // kHistoryCap * 2
    uint32_t in_rate_hz_      = 48000;
    uint32_t out_rate_hz_     = 48000;
    uint32_t taps_            = 32;
    uint32_t buffered_frames_ = 0;
    uint32_t first_frame_     = 0;
    double   phase_pos_       = 0.0;
};

} // namespace sr::audio::dsp
