#include "sr_audio/dsp.hpp"

#include <atomic>
#include <cstdint>

#if defined(_M_X64) || defined(_M_IX86)
#include <intrin.h>
#endif

namespace sr::audio::dsp {

void StereoToSurroundScalar(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;

void SanitizeFloatSse2(const float* src, float* dst, uint32_t count) noexcept;
void ApplyGainSoftLimitSse2(const float* src, float* dst, uint32_t count, float gain) noexcept;
void Pcm16ToFloatSse2(const int16_t* src, float* dst, uint32_t count) noexcept;
void FloatToPcm16Sse2(const float* src, int16_t* dst, uint32_t count) noexcept;
void StereoToSurroundSse2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;

void SanitizeFloatAvx2(const float* src, float* dst, uint32_t count) noexcept;
void ApplyGainSoftLimitAvx2(const float* src, float* dst, uint32_t count, float gain) noexcept;
void Pcm16ToFloatAvx2(const int16_t* src, float* dst, uint32_t count) noexcept;
void FloatToPcm16Avx2(const float* src, int16_t* dst, uint32_t count) noexcept;
void StereoToSurroundAvx2(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept;

namespace {

constexpr uint32_t kCapInitBit = 1u << 31;
constexpr uint32_t kCapSse2Bit = 1u << 0;
constexpr uint32_t kCapAvx2Bit = 1u << 1;
constexpr uint32_t kCapFmaBit  = 1u << 2;
constexpr uint32_t kCapNeonBit = 1u << 3;

std::atomic<uint32_t> g_caps_bits{0u};

uint32_t ProbeCapsOnce() noexcept {
    // Pure scalar bitmask with no dependent pointer reads: relaxed load avoids ARM64 ldar on every DSP call.
    uint32_t cached = g_caps_bits.load(std::memory_order_relaxed);
    if ((cached & kCapInitBit) != 0u) {
        return cached;
    }

    uint32_t bits = kCapInitBit;

#if defined(_M_X64) || defined(_M_IX86)
    int info[4] = {};
    __cpuid(info, 0);
    const int max_leaf = info[0];

    if (max_leaf >= 1) {
        __cpuidex(info, 1, 0);
        const bool has_sse2    = (info[3] & (1 << 26)) != 0;
        const bool has_osxsave = (info[2] & (1 << 27)) != 0;
        const bool has_avx     = (info[2] & (1 << 28)) != 0;
        const bool has_fma_bit = (info[2] & (1 << 12)) != 0;

        if (has_sse2) {
            bits |= kCapSse2Bit;
        }

        if (has_osxsave && has_avx) {
            const unsigned __int64 xcr0 = _xgetbv(0);
            const bool ymm_os_enabled   = (xcr0 & 0x6ULL) == 0x6ULL;
            if (ymm_os_enabled && max_leaf >= 7) {
                __cpuidex(info, 7, 0);
                // MSVC /arch:AVX2 contract allows emitting AVX2 + FMA3 + BMI1 + BMI2 instructions.
                const bool has_bmi1 = (info[1] & (1 << 3)) != 0;
                const bool has_avx2 = (info[1] & (1 << 5)) != 0;
                const bool has_bmi2 = (info[1] & (1 << 8)) != 0;
                if (has_avx2 && has_fma_bit && has_bmi1 && has_bmi2) {
                    bits |= kCapAvx2Bit | kCapFmaBit;
                }
            }
        }
    }
#elif defined(_M_ARM64)
    bits |= kCapNeonBit;
#endif

    g_caps_bits.store(bits, std::memory_order_relaxed);
    return bits;
}

} // namespace

DspCaps QueryDspCaps() noexcept {
    const uint32_t bits = ProbeCapsOnce();
    DspCaps caps{};
    caps.has_sse2 = (bits & kCapSse2Bit) != 0u;
    caps.has_avx2 = (bits & kCapAvx2Bit) != 0u;
    caps.has_fma  = (bits & kCapFmaBit) != 0u;
    caps.has_neon = (bits & kCapNeonBit) != 0u;
    return caps;
}

void SanitizeFloat(const float* src, float* dst, uint32_t count) noexcept {
    const uint32_t bits = ProbeCapsOnce();
#if defined(_M_X64) || defined(_M_IX86)
    if ((bits & kCapAvx2Bit) != 0u) {
        SanitizeFloatAvx2(src, dst, count);
        return;
    }
    if ((bits & kCapSse2Bit) != 0u) {
        SanitizeFloatSse2(src, dst, count);
        return;
    }
#elif defined(_M_ARM64)
    if ((bits & kCapNeonBit) != 0u) {
        SanitizeFloatSse2(src, dst, count);
        return;
    }
#endif
    SanitizeFloatScalar(src, dst, count);
}

void ApplyGainSoftLimit(const float* src, float* dst, uint32_t count, float gain) noexcept {
    const uint32_t bits = ProbeCapsOnce();
#if defined(_M_X64) || defined(_M_IX86)
    if ((bits & kCapAvx2Bit) != 0u) {
        ApplyGainSoftLimitAvx2(src, dst, count, gain);
        return;
    }
    if ((bits & kCapSse2Bit) != 0u) {
        ApplyGainSoftLimitSse2(src, dst, count, gain);
        return;
    }
#elif defined(_M_ARM64)
    if ((bits & kCapNeonBit) != 0u) {
        ApplyGainSoftLimitSse2(src, dst, count, gain);
        return;
    }
#endif
    ApplyGainSoftLimitScalar(src, dst, count, gain);
}

void Pcm16ToFloat(const int16_t* src, float* dst, uint32_t count) noexcept {
    const uint32_t bits = ProbeCapsOnce();
#if defined(_M_X64) || defined(_M_IX86)
    if ((bits & kCapAvx2Bit) != 0u) {
        Pcm16ToFloatAvx2(src, dst, count);
        return;
    }
    if ((bits & kCapSse2Bit) != 0u) {
        Pcm16ToFloatSse2(src, dst, count);
        return;
    }
#elif defined(_M_ARM64)
    if ((bits & kCapNeonBit) != 0u) {
        Pcm16ToFloatSse2(src, dst, count);
        return;
    }
#endif
    Pcm16ToFloatScalar(src, dst, count);
}

void FloatToPcm16(const float* src, int16_t* dst, uint32_t count) noexcept {
    const uint32_t bits = ProbeCapsOnce();
#if defined(_M_X64) || defined(_M_IX86)
    if ((bits & kCapAvx2Bit) != 0u) {
        FloatToPcm16Avx2(src, dst, count);
        return;
    }
    if ((bits & kCapSse2Bit) != 0u) {
        FloatToPcm16Sse2(src, dst, count);
        return;
    }
#elif defined(_M_ARM64)
    if ((bits & kCapNeonBit) != 0u) {
        FloatToPcm16Sse2(src, dst, count);
        return;
    }
#endif
    FloatToPcm16Scalar(src, dst, count);
}

void StereoToSurround(const float* stereo_src, float* dst, uint32_t frame_count, uint32_t out_channels) noexcept {
    const uint32_t bits = ProbeCapsOnce();
#if defined(_M_X64) || defined(_M_IX86)
    if ((bits & kCapAvx2Bit) != 0u) {
        StereoToSurroundAvx2(stereo_src, dst, frame_count, out_channels);
        return;
    }
    if ((bits & kCapSse2Bit) != 0u) {
        StereoToSurroundSse2(stereo_src, dst, frame_count, out_channels);
        return;
    }
#elif defined(_M_ARM64)
    if ((bits & kCapNeonBit) != 0u) {
        StereoToSurroundSse2(stereo_src, dst, frame_count, out_channels);
        return;
    }
#endif
    StereoToSurroundScalar(stereo_src, dst, frame_count, out_channels);
}

} // namespace sr::audio::dsp
