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

void ResampleStereoBlockAvx2(
    const float* coeffs,
    uint32_t     taps,
    uint32_t     num_phases,
    const float* input,
    double       phase_pos,
    double       step,
    float*       out_stereo,
    uint32_t     n_out) noexcept;

namespace {

constexpr double kPi = 3.14159265358979323846;

inline bool IsAllDigitalZero(const float* data, size_t float_count) noexcept {
    size_t i = 0;
#if defined(_M_X64) || defined(_M_IX86)
    const __m128i abs_mask = _mm_set1_epi32(0x7FFFFFFF);
    __m128i acc0 = _mm_setzero_si128();
    __m128i acc1 = _mm_setzero_si128();
    for (; i + 8u <= float_count; i += 8u) {
        const __m128i v0 = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), abs_mask);
        const __m128i v1 = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + 4u)), abs_mask);
        acc0 = _mm_or_si128(acc0, v0);
        acc1 = _mm_or_si128(acc1, v1);
    }
    const __m128i merged = _mm_or_si128(acc0, acc1);
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(merged, _mm_setzero_si128())) != 0xFFFF) {
        return false;
    }
#elif defined(_M_ARM64)
    const uint32x4_t abs_mask = vdupq_n_u32(0x7FFFFFFFu);
    uint32x4_t acc            = vdupq_n_u32(0u);
    for (; i + 4u <= float_count; i += 4u) {
        acc = vorrq_u32(acc, vandq_u32(vreinterpretq_u32_f32(vld1q_f32(data + i)), abs_mask));
    }
    if (vmaxvq_u32(acc) != 0u) {
        return false;
    }
#endif
    for (; i < float_count; ++i) {
        if (data[i] != 0.0f) {
            return false;
        }
    }
    return true;
}

inline void ConvolveStereoFrameInterp(
    const float* c0,
    const float* c1,
    float        alpha,
    const float* h,
    uint32_t     taps,
    float&       out_l,
    float&       out_r) noexcept
{
#if defined(_M_X64) || defined(_M_IX86)
    __m128 acc0 = _mm_setzero_ps();
    __m128 acc1 = _mm_setzero_ps();
    uint32_t k  = 0;

    if (alpha == 0.0f) {
        for (; k + 4u <= taps; k += 4u) {
            const __m128 cv  = _mm_load_ps(c0 + k);
            const __m128 c01 = _mm_unpacklo_ps(cv, cv);
            const __m128 c23 = _mm_unpackhi_ps(cv, cv);

            const __m128 h01 = _mm_loadu_ps(h + static_cast<size_t>(k) * 2u);
            const __m128 h23 = _mm_loadu_ps(h + static_cast<size_t>(k) * 2u + 4u);

            acc0 = _mm_add_ps(acc0, _mm_mul_ps(c01, h01));
            acc1 = _mm_add_ps(acc1, _mm_mul_ps(c23, h23));
        }
    } else {
        const __m128 v_alpha = _mm_set1_ps(alpha);
        for (; k + 4u <= taps; k += 4u) {
            const __m128 ca  = _mm_load_ps(c0 + k);
            const __m128 cb  = _mm_load_ps(c1 + k);
            const __m128 cv  = _mm_add_ps(ca, _mm_mul_ps(v_alpha, _mm_sub_ps(cb, ca)));
            const __m128 c01 = _mm_unpacklo_ps(cv, cv);
            const __m128 c23 = _mm_unpackhi_ps(cv, cv);

            const __m128 h01 = _mm_loadu_ps(h + static_cast<size_t>(k) * 2u);
            const __m128 h23 = _mm_loadu_ps(h + static_cast<size_t>(k) * 2u + 4u);

            acc0 = _mm_add_ps(acc0, _mm_mul_ps(c01, h01));
            acc1 = _mm_add_ps(acc1, _mm_mul_ps(c23, h23));
        }
    }

    const __m128 acc  = _mm_add_ps(acc0, acc1);
    const __m128 pair = _mm_add_ps(acc, _mm_movehl_ps(acc, acc));
    out_l             = _mm_cvtss_f32(pair);
    out_r             = _mm_cvtss_f32(_mm_shuffle_ps(pair, pair, 1));
#elif defined(_M_ARM64)
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    const float32x4_t v_alpha = vdupq_n_f32(alpha);
    uint32_t k = 0;
    for (; k + 4u <= taps; k += 4u) {
        const float32x4_t ca  = vld1q_f32(c0 + k);
        const float32x4_t cv  = (alpha == 0.0f)
                                    ? ca
                                    : vmlaq_f32(ca, v_alpha, vsubq_f32(vld1q_f32(c1 + k), ca));
        const float32x4_t c01 = vzip1q_f32(cv, cv);
        const float32x4_t c23 = vzip2q_f32(cv, cv);

        const float32x4_t h01 = vld1q_f32(h + static_cast<size_t>(k) * 2u);
        const float32x4_t h23 = vld1q_f32(h + static_cast<size_t>(k) * 2u + 4u);

        acc0 = vmlaq_f32(acc0, c01, h01);
        acc1 = vmlaq_f32(acc1, c23, h23);
    }
    const float32x4_t acc = vaddq_f32(acc0, acc1);
    const float32x2_t sum = vadd_f32(vget_low_f32(acc), vget_high_f32(acc));
    out_l = vget_lane_f32(sum, 0);
    out_r = vget_lane_f32(sum, 1);
#else
    float l = 0.0f;
    float r = 0.0f;
    for (uint32_t k = 0; k < taps; ++k) {
        const float w = c0[k] + alpha * (c1[k] - c0[k]);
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

    // Reconnecting an unchanged endpoint needs fresh sample history only.
    if (coeffs_ && history_ && in_rate_hz == in_rate_hz_ && out_rate_hz == out_rate_hz_ && taps == taps_) {
        Reset();
        return true;
    }
    // Allocate (kPhases + 1) rows so phase [0..kPhases-1] can linearly interpolate with phase + 1.
    const size_t coeff_count   = static_cast<size_t>(kPhases + 1u) * taps;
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

    const double ratio  = static_cast<double>(out_rate_hz) / static_cast<double>(in_rate_hz);
    const double cutoff = (ratio < 1.0) ? (0.92 * ratio) : 0.92;
    const double half   = static_cast<double>(taps) * 0.5;

    for (uint32_t p = 0; p <= kPhases; ++p) {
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
    Reset();
    return true;
}

void StereoResampler::Reset() noexcept {
    // Every valid frame is written by PushInputFrames before it can be read.
    first_frame_ = 0u;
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
    // Slide the read offset on every render tick. Compact only when an incoming
    // capture packet would cross the allocation's end.
    if (first_frame_ + buffered_frames_ + to_copy > kHistoryCap) {
        std::memmove(history_, history_ + static_cast<size_t>(first_frame_) * 2u,
                     static_cast<size_t>(buffered_frames_) * 2u * sizeof(float));
        first_frame_ = 0u;
    }
    std::memcpy(history_ + static_cast<size_t>(first_frame_ + buffered_frames_) * 2u,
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

    const float* const input = history_ + static_cast<size_t>(first_frame_) * 2u;
    if (IsAllDigitalZero(input + static_cast<size_t>(first_base) * 2u, zero_floats)) {
        std::memset(out_interleaved_stereo, 0, static_cast<size_t>(n_out) * 2u * sizeof(float));
    } else {
#if defined(_M_X64) || defined(_M_IX86)
        if (QueryDspCaps().has_avx2) {
            ResampleStereoBlockAvx2(
                coeffs_, taps_, kPhases, input, phase_pos_, step, out_interleaved_stereo, n_out);
        } else
#endif
        {
            for (uint32_t i = 0; i < n_out; ++i) {
                const double pos    = phase_pos_ + static_cast<double>(i) * step;
                const uint32_t base = static_cast<uint32_t>(pos);
                const double frac   = pos - static_cast<double>(base);
                const double scaled = frac * static_cast<double>(kPhases);
                uint32_t phase      = static_cast<uint32_t>(scaled);
                float alpha         = static_cast<float>(scaled - static_cast<double>(phase));
                if (phase >= kPhases) {
                    phase = kPhases - 1u;
                    alpha = 1.0f;
                }

                const float* const c0 = coeffs_ + static_cast<size_t>(phase) * taps_;
                const float* const c1 = coeffs_ + static_cast<size_t>(phase + 1u) * taps_;
                const float* const h  = input + static_cast<size_t>(base) * 2u;
                ConvolveStereoFrameInterp(
                    c0, c1, alpha, h, taps_,
                    out_interleaved_stereo[static_cast<size_t>(i) * 2u],
                    out_interleaved_stereo[static_cast<size_t>(i) * 2u + 1u]);
            }
        }
    }
    phase_pos_ += static_cast<double>(n_out) * step;

    const uint32_t want_consume = static_cast<uint32_t>(phase_pos_);
    const uint32_t consume      = (want_consume < buffered_frames_) ? want_consume : buffered_frames_;
    if (consume > 0u) {
        buffered_frames_ -= consume;
        first_frame_ = buffered_frames_ ? first_frame_ + consume : 0u;
        phase_pos_ -= static_cast<double>(consume);
    }

    return n_out;
}

uint32_t StereoResampler::AdvanceMuted(uint32_t max_out_frames, double rate_ratio_adjust) noexcept {
    if (!coeffs_ || !history_ || max_out_frames == 0u || buffered_frames_ < taps_) {
        return 0u;
    }

    if (!(rate_ratio_adjust > 0.0)) {
        rate_ratio_adjust = 1.0;
    } else if (rate_ratio_adjust < 0.5) {
        rate_ratio_adjust = 0.5;
    } else if (rate_ratio_adjust > 2.0) {
        rate_ratio_adjust = 2.0;
    }

    const double step       = (static_cast<double>(in_rate_hz_) / static_cast<double>(out_rate_hz_)) * rate_ratio_adjust;
    const uint32_t max_base = buffered_frames_ - taps_;
    if (phase_pos_ < 0.0) {
        phase_pos_ = 0.0;
    }
    if (static_cast<uint32_t>(phase_pos_) > max_base) {
        return 0u;
    }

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

    phase_pos_ += static_cast<double>(n_out) * step;
    const uint32_t want_consume = static_cast<uint32_t>(phase_pos_);
    const uint32_t consume      = (want_consume < buffered_frames_) ? want_consume : buffered_frames_;
    if (consume > 0u) {
        buffered_frames_ -= consume;
        first_frame_ = buffered_frames_ ? first_frame_ + consume : 0u;
        phase_pos_ -= static_cast<double>(consume);
    }
    return n_out;
}

} // namespace sr::audio::dsp
