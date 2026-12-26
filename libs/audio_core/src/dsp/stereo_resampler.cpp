#include "sr_audio/dsp.hpp"
#include "../internal/rt_assert.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <malloc.h>

#if defined(_M_X64) || defined(_M_IX86)
#include <emmintrin.h>
#elif defined(_M_ARM64)
#include <arm64_neon.h>
#endif

namespace sr::audio::dsp {

namespace {

constexpr double kPi = 3.14159265358979323846;

inline bool IsAllDigitalZero(const float* data, size_t float_count) noexcept {
    for (size_t i = 0; i < float_count; ++i) {
        if (data[i] != 0.0f) {
            return false;
        }
    }
    return true;
}

inline void ConvolveStereoFrame(const float* c, const float* h, uint32_t taps, float& out_l, float& out_r) noexcept {
#if defined(_M_X64) || defined(_M_IX86)
    __m128 acc = _mm_setzero_ps();
    uint32_t k = 0;
    for (; k + 4u <= taps; k += 4u) {
        const __m128 cv  = _mm_loadu_ps(c + k);
        const __m128 c01 = _mm_unpacklo_ps(cv, cv);
        const __m128 c23 = _mm_unpackhi_ps(cv, cv);

        const __m128 h01 = _mm_loadu_ps(h + static_cast<size_t>(k) * 2u);
        const __m128 h23 = _mm_loadu_ps(h + static_cast<size_t>(k) * 2u + 4u);

        acc = _mm_add_ps(acc, _mm_mul_ps(c01, h01));
        acc = _mm_add_ps(acc, _mm_mul_ps(c23, h23));
    }

    const __m128 hi   = _mm_movehl_ps(acc, acc);
    const __m128 pair = _mm_add_ps(acc, hi);
    alignas(16) float tmp[4]{};
    _mm_store_ps(tmp, pair);

    float l = tmp[0];
    float r = tmp[1];
    for (; k < taps; ++k) {
        const float w = c[k];
        l += w * h[static_cast<size_t>(k) * 2u];
        r += w * h[static_cast<size_t>(k) * 2u + 1u];
    }
    out_l = l;
    out_r = r;
#elif defined(_M_ARM64)
    float32x4_t acc = vdupq_n_f32(0.0f);
    uint32_t k      = 0;
    for (; k + 4u <= taps; k += 4u) {
        const float32x4_t cv  = vld1q_f32(c + k);
        const float32x4_t c01 = vzip1q_f32(cv, cv);
        const float32x4_t c23 = vzip2q_f32(cv, cv);

        const float32x4_t h01 = vld1q_f32(h + static_cast<size_t>(k) * 2u);
        const float32x4_t h23 = vld1q_f32(h + static_cast<size_t>(k) * 2u + 4u);

        acc = vmlaq_f32(acc, c01, h01);
        acc = vmlaq_f32(acc, c23, h23);
    }
    const float32x2_t sum = vadd_f32(vget_low_f32(acc), vget_high_f32(acc));
    float l               = vget_lane_f32(sum, 0);
    float r               = vget_lane_f32(sum, 1);
    for (; k < taps; ++k) {
        const float w = c[k];
        l += w * h[static_cast<size_t>(k) * 2u];
        r += w * h[static_cast<size_t>(k) * 2u + 1u];
    }
    out_l = l;
    out_r = r;
#else
    float l = 0.0f;
    float r = 0.0f;
    for (uint32_t k = 0; k < taps; ++k) {
        const float w = c[k];
        l += w * h[static_cast<size_t>(k) * 2u];
        r += w * h[static_cast<size_t>(k) * 2u + 1u];
    }
    out_l = l;
    out_r = r;
#endif
}

} // namespace

StereoResampler::StereoResampler() noexcept = default;

StereoResampler::~StereoResampler() noexcept {
    if (coeffs_) {
        _aligned_free(coeffs_);
        coeffs_ = nullptr;
    }
    if (history_) {
        _aligned_free(history_);
        history_ = nullptr;
    }
}

bool StereoResampler::Configure(uint32_t in_rate_hz, uint32_t out_rate_hz, uint32_t taps) noexcept {
    SR_ASSERT_NOT_RT_THREAD();

    if (in_rate_hz < 8000u || in_rate_hz > 384000u || out_rate_hz < 8000u || out_rate_hz > 384000u) {
        return false;
    }

    if (taps < 8u) {
        taps = 8u;
    } else if (taps > kMaxTaps) {
        taps = kMaxTaps;
    }
    // Round up to a multiple of 4 (<= kMaxTaps) for aligned SIMD inner loops
    taps = (taps + 3u) & ~3u;
    if (taps > kMaxTaps) {
        taps = kMaxTaps;
    }

    const size_t coeff_count   = static_cast<size_t>(kPhases) * taps;
    const size_t history_count = static_cast<size_t>(kHistoryCap) * 2u;

    float* new_coeffs  = static_cast<float*>(_aligned_malloc(coeff_count * sizeof(float), 32u));
    float* new_history = static_cast<float*>(_aligned_malloc(history_count * sizeof(float), 32u));
    if (!new_coeffs || !new_history) {
        if (new_coeffs) {
            _aligned_free(new_coeffs);
        }
        if (new_history) {
            _aligned_free(new_history);
        }
        return false;
    }

    std::memset(new_history, 0, history_count * sizeof(float));

    const double ratio  = static_cast<double>(out_rate_hz) / static_cast<double>(in_rate_hz);
    const double cutoff = (ratio < 1.0) ? (0.92 * ratio) : 0.92;
    const double half   = static_cast<double>(taps) * 0.5;

    for (uint32_t p = 0; p < kPhases; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(kPhases);
        float* const row  = new_coeffs + static_cast<size_t>(p) * taps;

        double sum = 0.0;
        double tmp[kMaxTaps]{};
        for (uint32_t k = 0; k < taps; ++k) {
            const double x = (static_cast<double>(k) - (half - 1.0)) - frac;
            double w       = 0.0;
            if (std::fabs(x) < half) {
                const double t = (x + half) / static_cast<double>(taps);
                w              = 0.42 - 0.5 * std::cos(2.0 * kPi * t) + 0.08 * std::cos(4.0 * kPi * t);
            }
            const double s = (std::fabs(x) < 1.0e-12) ? cutoff : (std::sin(kPi * cutoff * x) / (kPi * x));
            tmp[k]         = s * w;
            sum += tmp[k];
        }

        const double inv_sum = (std::fabs(sum) > 1.0e-12) ? (1.0 / sum) : 1.0;
        for (uint32_t k = 0; k < taps; ++k) {
            row[k] = static_cast<float>(tmp[k] * inv_sum);
        }
    }

    if (coeffs_) {
        _aligned_free(coeffs_);
    }
    if (history_) {
        _aligned_free(history_);
    }

    coeffs_          = new_coeffs;
    history_         = new_history;
    in_rate_hz_      = in_rate_hz;
    out_rate_hz_     = out_rate_hz;
    taps_            = taps;
    buffered_frames_ = 0u;
    phase_pos_       = 0.0;
    return true;
}

void StereoResampler::Reset() noexcept {
    if (history_) {
        std::memset(history_, 0, static_cast<size_t>(kHistoryCap) * 2u * sizeof(float));
    }
    buffered_frames_ = 0u;
    phase_pos_       = 0.0;
}

uint32_t StereoResampler::PushInputFrames(const float* interleaved_stereo, uint32_t frame_count) noexcept {
    if (!history_ || !interleaved_stereo || frame_count == 0u) {
        return 0u;
    }

    const uint32_t space = (buffered_frames_ < kHistoryCap) ? (kHistoryCap - buffered_frames_) : 0u;
    if (space == 0u) {
        return 0u;
    }

    const uint32_t to_copy = (frame_count < space) ? frame_count : space;
    std::memcpy(history_ + static_cast<size_t>(buffered_frames_) * 2u,
                interleaved_stereo,
                static_cast<size_t>(to_copy) * 2u * sizeof(float));
    buffered_frames_ += to_copy;
    return to_copy;
}

uint32_t StereoResampler::ReadOutputFrames(
    float*   out_interleaved_stereo,
    uint32_t max_out_frames,
    double   rate_ratio_adjust) noexcept {
    if (!coeffs_ || !history_ || !out_interleaved_stereo || max_out_frames == 0u) {
        return 0u;
    }
    if (buffered_frames_ < taps_) {
        return 0u;
    }

    if (!(rate_ratio_adjust > 0.0)) {
        rate_ratio_adjust = 1.0;
    } else if (rate_ratio_adjust < 0.5) {
        rate_ratio_adjust = 0.5;
    } else if (rate_ratio_adjust > 2.0) {
        rate_ratio_adjust = 2.0;
    }

    const double step = (static_cast<double>(in_rate_hz_) / static_cast<double>(out_rate_hz_)) * rate_ratio_adjust;
    const uint32_t max_base = buffered_frames_ - taps_;
    if (phase_pos_ < 0.0) {
        phase_pos_ = 0.0;
    }
    if (static_cast<uint32_t>(phase_pos_) > max_base) {
        return 0u;
    }

    // Determine exact producible output frame count for zero-skip check.
    // Any frame at pos with floor(pos) <= max_base (i.e. pos < max_base + 1) is valid.
    const double room = static_cast<double>(max_base + 1u) - phase_pos_;
    double est        = (room > 0.0) ? std::ceil(room / step) : 0.0;
    if (est < 0.0) {
        est = 0.0;
    }
    uint32_t n_out = (est > static_cast<double>(max_out_frames))
                         ? max_out_frames
                         : static_cast<uint32_t>(est);
    while (n_out > 0u && static_cast<uint32_t>(phase_pos_ + static_cast<double>(n_out - 1u) * step) > max_base) {
        --n_out;
    }
    while (n_out < max_out_frames && static_cast<uint32_t>(phase_pos_ + static_cast<double>(n_out) * step) <= max_base) {
        ++n_out;
    }
    if (n_out == 0u) {
        return 0u;
    }

    // Fast path: if the entire needed input window is exact digital zero, skip FIR while advancing phase identically
    const uint32_t first_base = static_cast<uint32_t>(phase_pos_);
    const uint32_t last_base  = static_cast<uint32_t>(phase_pos_ + static_cast<double>(n_out - 1u) * step);
    const size_t zero_floats  = static_cast<size_t>((last_base + taps_) - first_base) * 2u;

    if (IsAllDigitalZero(history_ + static_cast<size_t>(first_base) * 2u, zero_floats)) {
        std::memset(out_interleaved_stereo, 0, static_cast<size_t>(n_out) * 2u * sizeof(float));
    } else {
        for (uint32_t i = 0; i < n_out; ++i) {
            // Match the bounds calculation above. Repeated addition can land on
            // the opposite side of an integer frame at fractional sample rates.
            const double pos = phase_pos_ + static_cast<double>(i) * step;
            const uint32_t base = static_cast<uint32_t>(pos);
            const double frac   = pos - static_cast<double>(base);
            uint32_t phase      = static_cast<uint32_t>(frac * static_cast<double>(kPhases));
            if (phase >= kPhases) {
                phase = kPhases - 1u;
            }

            const float* const c = coeffs_ + static_cast<size_t>(phase) * taps_;
            const float* const h = history_ + static_cast<size_t>(base) * 2u;
            ConvolveStereoFrame(c, h, taps_, out_interleaved_stereo[static_cast<size_t>(i) * 2u],
                                out_interleaved_stereo[static_cast<size_t>(i) * 2u + 1u]);
        }
    }
    phase_pos_ += static_cast<double>(n_out) * step;

    const uint32_t want_consume = static_cast<uint32_t>(phase_pos_);
    const uint32_t consume      = (want_consume < buffered_frames_) ? want_consume : buffered_frames_;
    if (consume > 0u) {
        const uint32_t remain = buffered_frames_ - consume;
        if (remain > 0u) {
            std::memmove(history_, history_ + static_cast<size_t>(consume) * 2u,
                         static_cast<size_t>(remain) * 2u * sizeof(float));
        }
        buffered_frames_ = remain;
        phase_pos_ -= static_cast<double>(consume);
    }

    return n_out;
}

} // namespace sr::audio::dsp
