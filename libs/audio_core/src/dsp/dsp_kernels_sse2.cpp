#include "sr_audio/dsp.hpp"

#include <cstdint>
#include <cstring>

#if defined(_M_X64) || defined(_M_IX86)
#include <emmintrin.h>
#elif defined(_M_ARM64)
#include <arm64_neon.h>
#endif

namespace sr::audio::dsp {

void StereoToSurroundScalar(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;

#if defined(_M_X64) || defined(_M_IX86)

namespace {

inline __m128 Sanitize4Sse2(__m128 x) noexcept {
    const __m128i sign_mask  = _mm_set1_epi32(static_cast<int>(0x80000000u));
    const __m128i abs_mask   = _mm_set1_epi32(0x7FFFFFFF);
    const __m128i inf_bits   = _mm_set1_epi32(0x7F800000);
    const __m128i one_bits   = _mm_set1_epi32(0x3F800000);

    const __m128i xi         = _mm_castps_si128(x);
    const __m128i abs_xi     = _mm_and_si128(xi, abs_mask);
    const __m128i is_finite  = _mm_cmplt_epi32(abs_xi, inf_bits);
    const __m128i is_inf     = _mm_cmpeq_epi32(abs_xi, inf_bits);
    const __m128i signed_one = _mm_or_si128(_mm_and_si128(xi, sign_mask), one_bits);
    const __m128i res        = _mm_or_si128(_mm_and_si128(xi, is_finite),
                                            _mm_and_si128(signed_one, is_inf));
    return _mm_castsi128_ps(res);
}

} // namespace

void SanitizeFloatSse2(const float* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }

    uint32_t i = 0;
    for (; i + 4u <= count; i += 4u) {
        const __m128 x = _mm_loadu_ps(src + i);
        _mm_storeu_ps(dst + i, Sanitize4Sse2(x));
    }
    if (i < count) {
        SanitizeFloatScalar(src + i, dst + i, count - i);
    }
}

void ApplyGainSoftLimitSse2(const float* src, float* dst, uint32_t count, float gain) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    if (!(gain > 0.0f)) {
        std::memset(dst, 0, static_cast<size_t>(count) * sizeof(float));
        return;
    }

    uint32_t i = 0;
    if (gain <= 1.0f) {
        const __m128 v_gain    = _mm_set1_ps(gain);
        const __m128 v_pos_one = _mm_set1_ps(1.0f);
        const __m128 v_neg_one = _mm_set1_ps(-1.0f);

        for (; i + 4u <= count; i += 4u) {
            const __m128 x = Sanitize4Sse2(_mm_loadu_ps(src + i));
            __m128 v       = _mm_mul_ps(x, v_gain);
            v              = _mm_min_ps(v, v_pos_one);
            v              = _mm_max_ps(v, v_neg_one);
            _mm_storeu_ps(dst + i, v);
        }
        if (i < count) {
            ApplyGainSoftLimitScalar(src + i, dst + i, count - i, gain);
        }
        return;
    }

    const float clamped_gain = (gain > 4.0f) ? 4.0f : gain;
    const __m128 v_gain      = _mm_set1_ps(clamped_gain);
    const __m128 v_knee      = _mm_set1_ps(0.75f);
    const __m128 v_head      = _mm_set1_ps(0.25f);
    const __m128 v_inv_head  = _mm_set1_ps(4.0f);
    const __m128 v_one       = _mm_set1_ps(1.0f);
    const __m128 v_zero      = _mm_setzero_ps();
    const __m128 v_max_abs   = _mm_set1_ps(1.0e6f);
    const __m128 v_abs_mask  = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 v_sign_mask = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u)));

    for (; i + 4u <= count; i += 4u) {
        const __m128 x        = Sanitize4Sse2(_mm_loadu_ps(src + i));
        const __m128 v        = _mm_mul_ps(x, v_gain);
        const __m128 abs_v    = _mm_and_ps(v, v_abs_mask);
        const __m128 mask_lin = _mm_cmple_ps(abs_v, v_knee);

        if (_mm_movemask_ps(mask_lin) == 0xF) {
            _mm_storeu_ps(dst + i, v);
            continue;
        }

        const __m128 c_abs    = _mm_min_ps(abs_v, v_max_abs);
        const __m128 u        = _mm_mul_ps(_mm_max_ps(_mm_sub_ps(c_abs, v_knee), v_zero), v_inv_head);
        const __m128 denom    = _mm_sqrt_ps(_mm_add_ps(v_one, _mm_mul_ps(u, u)));
        const __m128 mag      = _mm_add_ps(v_knee, _mm_mul_ps(v_head, _mm_div_ps(u, denom)));
        const __m128 shaped   = _mm_or_ps(_mm_and_ps(v, v_sign_mask), mag);

        const __m128 res      = _mm_or_ps(_mm_and_ps(mask_lin, v), _mm_andnot_ps(mask_lin, shaped));
        _mm_storeu_ps(dst + i, res);
    }

    if (i < count) {
        ApplyGainSoftLimitScalar(src + i, dst + i, count - i, clamped_gain);
    }
}

void Pcm16ToFloatSse2(const int16_t* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }

    const __m128 v_scale = _mm_set1_ps(1.0f / 32768.0f);
    uint32_t i           = 0;
    for (; i + 8u <= count; i += 8u) {
        const __m128i s16  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m128i sign = _mm_srai_epi16(s16, 15);
        const __m128i lo32 = _mm_unpacklo_epi16(s16, sign);
        const __m128i hi32 = _mm_unpackhi_epi16(s16, sign);

        _mm_storeu_ps(dst + i, _mm_mul_ps(_mm_cvtepi32_ps(lo32), v_scale));
        _mm_storeu_ps(dst + i + 4u, _mm_mul_ps(_mm_cvtepi32_ps(hi32), v_scale));
    }

    if (i < count) {
        Pcm16ToFloatScalar(src + i, dst + i, count - i);
    }
}

void FloatToPcm16Sse2(const float* src, int16_t* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }

    const __m128 v_pos_one = _mm_set1_ps(1.0f);
    const __m128 v_neg_one = _mm_set1_ps(-1.0f);
    const __m128 v_scale   = _mm_set1_ps(32767.0f);

    uint32_t i = 0;
    for (; i + 8u <= count; i += 8u) {
        __m128 f0 = Sanitize4Sse2(_mm_loadu_ps(src + i));
        __m128 f1 = Sanitize4Sse2(_mm_loadu_ps(src + i + 4u));

        f0 = _mm_max_ps(_mm_min_ps(f0, v_pos_one), v_neg_one);
        f1 = _mm_max_ps(_mm_min_ps(f1, v_pos_one), v_neg_one);

        const __m128i i0 = _mm_cvtps_epi32(_mm_mul_ps(f0, v_scale));
        const __m128i i1 = _mm_cvtps_epi32(_mm_mul_ps(f1, v_scale));
        const __m128i p  = _mm_packs_epi32(i0, i1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), p);
    }

    if (i < count) {
        FloatToPcm16Scalar(src + i, dst + i, count - i);
    }
}

void StereoToSurroundSse2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    if (!stereo_src || !dst || frame_count == 0u || out_channels == 0u) {
        return;
    }

    if (out_channels == 1u) {
        const __m128 v_half = _mm_set1_ps(0.5f);
        uint32_t i          = 0;
        for (; i + 4u <= frame_count; i += 4u) {
            const __m128 s0 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 s1 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u + 4u);
            const __m128 L  = _mm_shuffle_ps(s0, s1, _MM_SHUFFLE(2, 0, 2, 0));
            const __m128 R  = _mm_shuffle_ps(s0, s1, _MM_SHUFFLE(3, 1, 3, 1));
            _mm_storeu_ps(dst + i, _mm_mul_ps(_mm_add_ps(L, R), v_half));
        }
        if (i < frame_count) {
            StereoToSurroundScalar(stereo_src + static_cast<size_t>(i) * 2u, dst + i, frame_count - i, 1u);
        }
        return;
    }

    if (out_channels == 4u) {
        const __m128 zero = _mm_setzero_ps();
        uint32_t i        = 0;
        for (; i + 2u <= frame_count; i += 2u) {
            const __m128 lr01 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 f0   = _mm_movelh_ps(lr01, zero);
            const __m128 f1   = _mm_movehl_ps(zero, lr01);
            float* const out  = dst + static_cast<size_t>(i) * 4u;
            _mm_storeu_ps(out, f0);
            _mm_storeu_ps(out + 4u, f1);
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
        const __m128 zero = _mm_setzero_ps();
        uint32_t i        = 0;
        for (; i + 2u <= frame_count; i += 2u) {
            const __m128 lr01 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 f0   = _mm_movelh_ps(lr01, zero);
            const __m128 f1   = _mm_movehl_ps(zero, lr01);
            float* const out  = dst + static_cast<size_t>(i) * 6u;
            _mm_storeu_ps(out, f0);
            out[4] = 0.0f;
            out[5] = 0.0f;
            _mm_storeu_ps(out + 6u, f1);
            out[10] = 0.0f;
            out[11] = 0.0f;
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
        const __m128 zero = _mm_setzero_ps();
        uint32_t i        = 0;
        for (; i + 2u <= frame_count; i += 2u) {
            const __m128 lr01 = _mm_loadu_ps(stereo_src + static_cast<size_t>(i) * 2u);
            const __m128 f0   = _mm_movelh_ps(lr01, zero);
            const __m128 f1   = _mm_movehl_ps(zero, lr01);
            float* const out  = dst + static_cast<size_t>(i) * 8u;
            _mm_storeu_ps(out, f0);
            _mm_storeu_ps(out + 4u, zero);
            _mm_storeu_ps(out + 8u, f1);
            _mm_storeu_ps(out + 12u, zero);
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

#elif defined(_M_ARM64)

namespace {

inline float32x4_t Sanitize4Neon(float32x4_t x) noexcept {
    const uint32x4_t sign_mask  = vdupq_n_u32(0x80000000u);
    const uint32x4_t abs_mask   = vdupq_n_u32(0x7FFFFFFFu);
    const uint32x4_t inf_bits   = vdupq_n_u32(0x7F800000u);
    const uint32x4_t one_bits   = vdupq_n_u32(0x3F800000u);

    const uint32x4_t xi         = vreinterpretq_u32_f32(x);
    const uint32x4_t abs_xi     = vandq_u32(xi, abs_mask);
    const uint32x4_t is_finite  = vcltq_u32(abs_xi, inf_bits);
    const uint32x4_t is_inf     = vceqq_u32(abs_xi, inf_bits);
    const uint32x4_t signed_one = vorrq_u32(vandq_u32(xi, sign_mask), one_bits);
    const uint32x4_t res        = vorrq_u32(vandq_u32(xi, is_finite),
                                            vandq_u32(signed_one, is_inf));
    return vreinterpretq_f32_u32(res);
}

} // namespace

void SanitizeFloatSse2(const float* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    uint32_t i = 0;
    for (; i + 4u <= count; i += 4u) {
        vst1q_f32(dst + i, Sanitize4Neon(vld1q_f32(src + i)));
    }
    if (i < count) {
        SanitizeFloatScalar(src + i, dst + i, count - i);
    }
}

void ApplyGainSoftLimitSse2(const float* src, float* dst, uint32_t count, float gain) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    if (!(gain > 0.0f)) {
        std::memset(dst, 0, static_cast<size_t>(count) * sizeof(float));
        return;
    }

    uint32_t i = 0;
    if (gain <= 1.0f) {
        const float32x4_t v_gain    = vdupq_n_f32(gain);
        const float32x4_t v_pos_one = vdupq_n_f32(1.0f);
        const float32x4_t v_neg_one = vdupq_n_f32(-1.0f);
        for (; i + 4u <= count; i += 4u) {
            float32x4_t x = Sanitize4Neon(vld1q_f32(src + i));
            float32x4_t v = vmulq_f32(x, v_gain);
            v             = vmaxq_f32(vminq_f32(v, v_pos_one), v_neg_one);
            vst1q_f32(dst + i, v);
        }
        if (i < count) {
            ApplyGainSoftLimitScalar(src + i, dst + i, count - i, gain);
        }
        return;
    }

    const float clamped_gain   = (gain > 4.0f) ? 4.0f : gain;
    const float32x4_t v_gain   = vdupq_n_f32(clamped_gain);
    const float32x4_t v_knee   = vdupq_n_f32(0.75f);
    const float32x4_t v_head   = vdupq_n_f32(0.25f);
    const float32x4_t v_inv    = vdupq_n_f32(4.0f);
    const float32x4_t v_one    = vdupq_n_f32(1.0f);
    const float32x4_t v_zero   = vdupq_n_f32(0.0f);
    const float32x4_t v_maxabs = vdupq_n_f32(1.0e6f);
    const uint32x4_t  sign_msk = vdupq_n_u32(0x80000000u);

    for (; i + 4u <= count; i += 4u) {
        const float32x4_t x        = Sanitize4Neon(vld1q_f32(src + i));
        const float32x4_t v        = vmulq_f32(x, v_gain);
        const float32x4_t abs_v    = vabsq_f32(v);
        const uint32x4_t  mask_lin = vcleq_f32(abs_v, v_knee);

        const float32x4_t c_abs    = vminq_f32(abs_v, v_maxabs);
        const float32x4_t u        = vmulq_f32(vmaxq_f32(vsubq_f32(c_abs, v_knee), v_zero), v_inv);
        const float32x4_t denom    = vsqrtq_f32(vaddq_f32(v_one, vmulq_f32(u, u)));
        const float32x4_t mag      = vaddq_f32(v_knee, vmulq_f32(v_head, vdivq_f32(u, denom)));
        const float32x4_t shaped   = vreinterpretq_f32_u32(
            vorrq_u32(vandq_u32(vreinterpretq_u32_f32(v), sign_msk), vreinterpretq_u32_f32(mag)));
        vst1q_f32(dst + i, vbslq_f32(mask_lin, v, shaped));
    }

    if (i < count) {
        ApplyGainSoftLimitScalar(src + i, dst + i, count - i, clamped_gain);
    }
}

void Pcm16ToFloatSse2(const int16_t* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    const float32x4_t v_scale = vdupq_n_f32(1.0f / 32768.0f);
    uint32_t i                = 0;
    for (; i + 8u <= count; i += 8u) {
        const int16x8_t s16 = vld1q_s16(src + i);
        const int32x4_t lo  = vmovl_s16(vget_low_s16(s16));
        const int32x4_t hi  = vmovl_s16(vget_high_s16(s16));
        vst1q_f32(dst + i, vmulq_f32(vcvtq_f32_s32(lo), v_scale));
        vst1q_f32(dst + i + 4u, vmulq_f32(vcvtq_f32_s32(hi), v_scale));
    }
    if (i < count) {
        Pcm16ToFloatScalar(src + i, dst + i, count - i);
    }
}

void FloatToPcm16Sse2(const float* src, int16_t* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    const float32x4_t v_pos_one = vdupq_n_f32(1.0f);
    const float32x4_t v_neg_one = vdupq_n_f32(-1.0f);
    const float32x4_t v_scale   = vdupq_n_f32(32767.0f);

    uint32_t i = 0;
    for (; i + 8u <= count; i += 8u) {
        float32x4_t f0 = vmaxq_f32(vminq_f32(Sanitize4Neon(vld1q_f32(src + i)), v_pos_one), v_neg_one);
        float32x4_t f1 = vmaxq_f32(vminq_f32(Sanitize4Neon(vld1q_f32(src + i + 4u)), v_pos_one), v_neg_one);
        const int32x4_t i0 = vcvtnq_s32_f32(vmulq_f32(f0, v_scale));
        const int32x4_t i1 = vcvtnq_s32_f32(vmulq_f32(f1, v_scale));
        vst1q_s16(dst + i, vcombine_s16(vqmovn_s32(i0), vqmovn_s32(i1)));
    }
    if (i < count) {
        FloatToPcm16Scalar(src + i, dst + i, count - i);
    }
}

void StereoToSurroundSse2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    StereoToSurroundScalar(stereo_src, dst, frame_count, out_channels);
}

#else

void SanitizeFloatSse2(const float* src, float* dst, uint32_t count) noexcept {
    SanitizeFloatScalar(src, dst, count);
}
void ApplyGainSoftLimitSse2(const float* src, float* dst, uint32_t count, float gain) noexcept {
    ApplyGainSoftLimitScalar(src, dst, count, gain);
}
void Pcm16ToFloatSse2(const int16_t* src, float* dst, uint32_t count) noexcept {
    Pcm16ToFloatScalar(src, dst, count);
}
void FloatToPcm16Sse2(const float* src, int16_t* dst, uint32_t count) noexcept {
    FloatToPcm16Scalar(src, dst, count);
}
void StereoToSurroundSse2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    StereoToSurroundScalar(stereo_src, dst, frame_count, out_channels);
}

#endif

} // namespace sr::audio::dsp
