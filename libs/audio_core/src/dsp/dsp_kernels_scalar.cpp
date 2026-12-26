#include "sr_audio/dsp.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sr::audio::dsp {

namespace {

inline float SanitizeSampleScalar(float x) noexcept {
    const uint32_t bits     = std::bit_cast<uint32_t>(x);
    const uint32_t abs_bits = bits & 0x7FFFFFFFu;
    if (abs_bits < 0x7F800000u) {
        return x;
    }
    if (abs_bits == 0x7F800000u) {
        return std::bit_cast<float>((bits & 0x80000000u) | 0x3F800000u);
    }
    return 0.0f;
}

inline float CopySignBits(float mag, float sign_src) noexcept {
    const uint32_t s = std::bit_cast<uint32_t>(sign_src) & 0x80000000u;
    const uint32_t m = std::bit_cast<uint32_t>(mag) & 0x7FFFFFFFu;
    return std::bit_cast<float>(s | m);
}

} // namespace

void SanitizeFloatScalar(const float* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        dst[i] = SanitizeSampleScalar(src[i]);
    }
}

void ApplyGainSoftLimitScalar(const float* src, float* dst, uint32_t count, float gain) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    if (!(gain > 0.0f)) {
        std::memset(dst, 0, static_cast<size_t>(count) * sizeof(float));
        return;
    }

    if (gain <= 1.0f) {
        for (uint32_t i = 0; i < count; ++i) {
            const float x = SanitizeSampleScalar(src[i]);
            float v = x * gain;
            if (v > 1.0f) {
                v = 1.0f;
            } else if (v < -1.0f) {
                v = -1.0f;
            }
            dst[i] = v;
        }
        return;
    }

    const float clamped_gain = (gain > 4.0f) ? 4.0f : gain;
    constexpr float kKnee    = 0.75f;
    constexpr float kHead    = 0.25f;
    constexpr float kInvHead = 4.0f;
    constexpr float kMaxAbs  = 1.0e6f;

    for (uint32_t i = 0; i < count; ++i) {
        const float x     = SanitizeSampleScalar(src[i]);
        const float v     = x * clamped_gain;
        const float abs_v = std::fabs(v);
        if (abs_v <= kKnee) {
            dst[i] = v;
        } else {
            const float c_abs = (abs_v > kMaxAbs) ? kMaxAbs : abs_v;
            const float u     = (c_abs - kKnee) * kInvHead;
            const float denom = std::sqrt(1.0f + u * u);
            const float mag   = kKnee + kHead * (u / denom);
            dst[i]            = CopySignBits(mag, v);
        }
    }
}

void Pcm16ToFloatScalar(const int16_t* src, float* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    constexpr float kScale = 1.0f / 32768.0f;
    for (uint32_t i = 0; i < count; ++i) {
        dst[i] = static_cast<float>(src[i]) * kScale;
    }
}

void FloatToPcm16Scalar(const float* src, int16_t* dst, uint32_t count) noexcept {
    if (!src || !dst || count == 0u) {
        return;
    }
    constexpr float kScale = 32767.0f;
    for (uint32_t i = 0; i < count; ++i) {
        float x = SanitizeSampleScalar(src[i]);
        if (x > 1.0f) {
            x = 1.0f;
        } else if (x < -1.0f) {
            x = -1.0f;
        }
        long iv = std::lrintf(x * kScale);
        if (iv > 32767L) {
            iv = 32767L;
        } else if (iv < -32768L) {
            iv = -32768L;
        }
        dst[i] = static_cast<int16_t>(iv);
    }
}

void StereoToSurroundScalar(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    if (!stereo_src || !dst || frame_count == 0u || out_channels == 0u) {
        return;
    }

    if (out_channels == 1u) {
        for (uint32_t i = 0; i < frame_count; ++i) {
            const size_t s = static_cast<size_t>(i) * 2u;
            dst[i]         = 0.5f * (stereo_src[s] + stereo_src[s + 1u]);
        }
        return;
    }

    if (out_channels == 2u) {
        if (dst != stereo_src) {
            std::memmove(dst, stereo_src, static_cast<size_t>(frame_count) * 2u * sizeof(float));
        }
        return;
    }

    for (uint32_t i = 0; i < frame_count; ++i) {
        const size_t s   = static_cast<size_t>(i) * 2u;
        float* const out = dst + static_cast<size_t>(i) * out_channels;
        out[0]           = stereo_src[s];
        out[1]           = stereo_src[s + 1u];
        for (uint32_t c = 2u; c < out_channels; ++c) {
            out[c] = 0.0f;
        }
    }
}

} // namespace sr::audio::dsp
