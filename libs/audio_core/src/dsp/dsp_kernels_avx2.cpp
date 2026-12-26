#include "sr_audio/dsp.hpp"

#include <cstdint>
#include <cstring>

#if defined(_M_X64) || defined(_M_IX86)
#include <immintrin.h>
#endif

namespace sr::audio::dsp {

void StereoToSurroundScalar(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;
void SanitizeFloatSse2(const float* src, float* dst, uint32_t count) noexcept;
void ApplyGainSoftLimitSse2(const float* src, float* dst, uint32_t count, float gain) noexcept;
void Pcm16ToFloatSse2(const int16_t* src, float* dst, uint32_t count) noexcept;
void FloatToPcm16Sse2(const float* src, int16_t* dst, uint32_t count) noexcept;
void StereoToSurroundSse2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;

#if defined(_M_X64) || defined(_M_IX86)

namespace {

inline __m256 Sanitize8Avx2(__m256 x) noexcept {
    const __m256i sign_mask  = _mm256_set1_epi32(static_cast<int>(0x80000000u));
    const __m256i abs_mask   = _mm256_set1_epi32(0x7FFFFFFF);
    const __m256i inf_bits   = _mm256_set1_epi32(0x7F800000);
    const __m256i one_bits   = _mm256_set1_epi32(0x3F800000);

    const __m256i xi         = _mm256_castps_si256(x);
    const __m256i abs_xi     = _mm256_and_si256(xi, abs_mask);
    const __m256i is_finite  = _mm256_cmpgt_epi32(inf_bits, abs_xi);
    const __m256i is_inf     = _mm256_cmpeq_epi32(abs_xi, inf_bits);
    const __m256i signed_one = _mm256_or_si256(_mm256_and_si256(xi, sign_mask), one_bits);
    const __m256i res        = _mm256_or_si256(_mm256_and_si256(xi, is_finite),
                                               _mm256_and_si256(signed_one, is_inf));
    return _mm256_castsi256_ps(res);
}

} // namespace

void SanitizeFloatAvx2(const float* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }

    uint32_t i = 0;
    for (; i + 8u <= count; i += 8u) {
        const __m256 x = _mm256_loadu_ps(src + i);
        _mm256_storeu_ps(dst + i, Sanitize8Avx2(x));
    }
    if (i < count) {
        SanitizeFloatScalar(src + i, dst + i, count - i);
    }
}

void ApplyGainSoftLimitAvx2(const float* src, float* dst, uint32_t count, float gain) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    if (!(gain > 0.0f)) {
        std::memset(dst, 0, static_cast<size_t>(count) * sizeof(float));
        return;
    }

    uint32_t i = 0;
    if (gain <= 1.0f) {
        const __m256 v_gain    = _mm256_set1_ps(gain);
        const __m256 v_pos_one = _mm256_set1_ps(1.0f);
        const __m256 v_neg_one = _mm256_set1_ps(-1.0f);

        for (; i + 8u <= count; i += 8u) {
            const __m256 x = Sanitize8Avx2(_mm256_loadu_ps(src + i));
            __m256 v       = _mm256_mul_ps(x, v_gain);
            v              = _mm256_min_ps(v, v_pos_one);
            v              = _mm256_max_ps(v, v_neg_one);
            _mm256_storeu_ps(dst + i, v);
        }
        if (i < count) {
            ApplyGainSoftLimitScalar(src + i, dst + i, count - i, gain);
        }
        return;
    }

    const float clamped_gain = (gain > 4.0f) ? 4.0f : gain;
    const __m256 v_gain      = _mm256_set1_ps(clamped_gain);
    const __m256 v_knee      = _mm256_set1_ps(0.75f);
    const __m256 v_head      = _mm256_set1_ps(0.25f);
    const __m256 v_inv_head  = _mm256_set1_ps(4.0f);
    const __m256 v_one       = _mm256_set1_ps(1.0f);
    const __m256 v_zero      = _mm256_setzero_ps();
    const __m256 v_max_abs   = _mm256_set1_ps(1.0e6f);
    const __m256 v_abs_mask  = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    const __m256 v_sign_mask = _mm256_castsi256_ps(_mm256_set1_epi32(static_cast<int>(0x80000000u)));

    for (; i + 8u <= count; i += 8u) {
        const __m256 x        = Sanitize8Avx2(_mm256_loadu_ps(src + i));
        const __m256 v        = _mm256_mul_ps(x, v_gain);
        const __m256 abs_v    = _mm256_and_ps(v, v_abs_mask);
        const __m256 mask_lin = _mm256_cmp_ps(abs_v, v_knee, _CMP_LE_OQ);

        const __m256 c_abs    = _mm256_min_ps(abs_v, v_max_abs);
        const __m256 u        = _mm256_mul_ps(_mm256_max_ps(_mm256_sub_ps(c_abs, v_knee), v_zero), v_inv_head);
        const __m256 denom    = _mm256_sqrt_ps(_mm256_add_ps(v_one, _mm256_mul_ps(u, u)));
        const __m256 mag      = _mm256_add_ps(v_knee, _mm256_mul_ps(v_head, _mm256_div_ps(u, denom)));
        const __m256 shaped   = _mm256_or_ps(_mm256_and_ps(v, v_sign_mask), mag);

        const __m256 res      = _mm256_blendv_ps(shaped, v, mask_lin);
        _mm256_storeu_ps(dst + i, res);
    }

    if (i < count) {
        ApplyGainSoftLimitScalar(src + i, dst + i, count - i, clamped_gain);
    }
}

void Pcm16ToFloatAvx2(const int16_t* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }

    const __m256 v_scale = _mm256_set1_ps(1.0f / 32768.0f);
    uint32_t i           = 0;
    for (; i + 8u <= count; i += 8u) {
        const __m128i s16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m256i i32 = _mm256_cvtepi16_epi32(s16);
        const __m256 f32  = _mm256_mul_ps(_mm256_cvtepi32_ps(i32), v_scale);
        _mm256_storeu_ps(dst + i, f32);
    }
    if (i < count) {
        Pcm16ToFloatScalar(src + i, dst + i, count - i);
    }
}

void FloatToPcm16Avx2(const float* src, int16_t* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }

    const __m256 v_pos_one = _mm256_set1_ps(1.0f);
    const __m256 v_neg_one = _mm256_set1_ps(-1.0f);
    const __m256 v_scale   = _mm256_set1_ps(32767.0f);

    uint32_t i = 0;
    for (; i + 16u <= count; i += 16u) {
        __m256 f0 = Sanitize8Avx2(_mm256_loadu_ps(src + i));
        __m256 f1 = Sanitize8Avx2(_mm256_loadu_ps(src + i + 8u));

        f0 = _mm256_max_ps(_mm256_min_ps(f0, v_pos_one), v_neg_one);
        f1 = _mm256_max_ps(_mm256_min_ps(f1, v_pos_one), v_neg_one);

        const __m256i i0     = _mm256_cvtps_epi32(_mm256_mul_ps(f0, v_scale));
        const __m256i i1     = _mm256_cvtps_epi32(_mm256_mul_ps(f1, v_scale));
        const __m256i packed = _mm256_packs_epi32(i0, i1);
        const __m256i fixed  = _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), fixed);
    }

    for (; i + 8u <= count; i += 8u) {
        __m256 f0 = Sanitize8Avx2(_mm256_loadu_ps(src + i));
        f0        = _mm256_max_ps(_mm256_min_ps(f0, v_pos_one), v_neg_one);

        const __m256i i0     = _mm256_cvtps_epi32(_mm256_mul_ps(f0, v_scale));
        const __m128i lo     = _mm256_castsi256_si128(i0);
        const __m128i hi     = _mm256_extracti128_si256(i0, 1);
        const __m128i packed = _mm_packs_epi32(lo, hi);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), packed);
    }

    if (i < count) {
        FloatToPcm16Scalar(src + i, dst + i, count - i);
    }
}

void StereoToSurroundAvx2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    if (!stereo_src || !dst || frame_count == 0u || out_channels == 0u) {
        return;
    }

    if (out_channels == 4u) {
        const __m128 zero128 = _mm_setzero_ps();
        uint32_t i           = 0;
        for (; i + 2u <= frame_count; i += 2u) {
            const __m128 lr01 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 f0   = _mm_movelh_ps(lr01, zero128);
            const __m128 f1   = _mm_movehl_ps(zero128, lr01);
            const __m256 out8 = _mm256_insertf128_ps(_mm256_castps128_ps256(f0), f1, 1);
            _mm256_storeu_ps(dst + static_cast<size_t>(i) * 4u, out8);
        }
        if (i < frame_count) {
            StereoToSurroundScalar(stereo_src + static_cast<size_t>(i) * 2u,
                                   dst + static_cast<size_t>(i) * 4u,
                                   frame_count - i,
                                   4u);
        }
        return;
    }

    if (out_channels == 6u) {
        const __m128 zero128 = _mm_setzero_ps();
        uint32_t i           = 0;
        for (; i + 2u <= frame_count; i += 2u) {
            const __m128 lr01 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 lo   = _mm_movelh_ps(lr01, zero128);
            const __m128 hi   = _mm_shuffle_ps(zero128, lr01, _MM_SHUFFLE(3, 2, 0, 0));
            const __m256 w0   = _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1);
            float* const out  = dst + static_cast<size_t>(i) * 6u;
            _mm256_storeu_ps(out, w0);
            _mm_storeu_ps(out + 8u, zero128);
        }
        if (i < frame_count) {
            StereoToSurroundScalar(stereo_src + static_cast<size_t>(i) * 2u,
                                   dst + static_cast<size_t>(i) * 6u,
                                   frame_count - i,
                                   6u);
        }
        return;
    }

    if (out_channels == 8u) {
        const __m128 zero128 = _mm_setzero_ps();
        uint32_t i           = 0;
        for (; i + 2u <= frame_count; i += 2u) {
            const __m128 lr01 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 f0   = _mm_movelh_ps(lr01, zero128);
            const __m128 f1   = _mm_movehl_ps(zero128, lr01);
            const __m256 w0   = _mm256_insertf128_ps(_mm256_castps128_ps256(f0), zero128, 1);
            const __m256 w1   = _mm256_insertf128_ps(_mm256_castps128_ps256(f1), zero128, 1);
            float* const out  = dst + static_cast<size_t>(i) * 8u;
            _mm256_storeu_ps(out, w0);
            _mm256_storeu_ps(out + 8u, w1);
        }
        if (i < frame_count) {
            StereoToSurroundScalar(stereo_src + static_cast<size_t>(i) * 2u,
                                   dst + static_cast<size_t>(i) * 8u,
                                   frame_count - i,
                                   8u);
        }
        return;
    }

    StereoToSurroundScalar(stereo_src, dst, frame_count, out_channels);
}

#else

void SanitizeFloatAvx2(const float* src, float* dst, uint32_t count) noexcept {
    SanitizeFloatSse2(src, dst, count);
}
void ApplyGainSoftLimitAvx2(const float* src, float* dst, uint32_t count, float gain) noexcept {
    ApplyGainSoftLimitSse2(src, dst, count, gain);
}
void Pcm16ToFloatAvx2(const int16_t* src, float* dst, uint32_t count) noexcept {
    Pcm16ToFloatSse2(src, dst, count);
}
void FloatToPcm16Avx2(const float* src, int16_t* dst, uint32_t count) noexcept {
    FloatToPcm16Sse2(src, dst, count);
}
void StereoToSurroundAvx2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    StereoToSurroundSse2(stereo_src, dst, frame_count, out_channels);
}

#endif

} // namespace sr::audio::dsp
