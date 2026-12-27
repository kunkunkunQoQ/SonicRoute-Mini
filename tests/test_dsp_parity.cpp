#include "sr_test_kit.hpp"

#include "sr_audio/dsp.hpp"
#include "internal/rt_assert.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace sr::test {
void     ResetRtAllocViolations() noexcept;
uint64_t GetRtAllocViolations() noexcept;
} // namespace sr::test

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
} // namespace sr::audio::dsp

namespace {

using namespace sr::audio::dsp;

std::vector<float> BuildEdgeVector(uint32_t count) {
    const float qnan_pos = std::bit_cast<float>(0x7FC00001u);
    const float qnan_neg = std::bit_cast<float>(0xFFC00002u);
    const float snan     = std::bit_cast<float>(0x7FA00003u);
    const float pinf     = std::numeric_limits<float>::infinity();
    const float ninf     = -std::numeric_limits<float>::infinity();
    const float sub_pos  = std::bit_cast<float>(0x00000007u);
    const float sub_neg  = std::bit_cast<float>(0x80000007u);

    const float seeds[] = {
        0.0f, -0.0f, 1.0f, -1.0f,
        0.74999f, 0.75f, 0.75001f, -0.75f,
        0.5f, -0.5f, 0.25f, -0.25f,
        sub_pos, sub_neg,
        std::numeric_limits<float>::min(), -std::numeric_limits<float>::min(),
        qnan_pos, qnan_neg, snan,
        pinf, ninf,
        1.0e7f, -1.0e7f,
        3.0e38f, -3.0e38f,
        1.25f, -1.25f, 2.5f, -2.5f,
    };
    const size_t seed_count = sizeof(seeds) / sizeof(seeds[0]);

    std::vector<float> out(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (i < seed_count) {
            out[i] = seeds[i];
        } else {
            // Deterministic varied waveform + periodic spikes
            const double t = static_cast<double>(i) * 0.137;
            out[i] = static_cast<float>(std::sin(t) * 1.4);
            if ((i % 97u) == 0u) out[i] = qnan_pos;
            if ((i % 101u) == 0u) out[i] = pinf;
            if ((i % 103u) == 0u) out[i] = ninf;
            if ((i % 107u) == 0u) out[i] = sub_pos;
            if ((i % 109u) == 0u) out[i] = -1.0e7f;
        }
    }
    return out;
}

void ExpectFloatArraysNear(const std::vector<float>& a, const std::vector<float>& b, float eps) {
    SR_REQUIRE_EQ(a.size(), b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        SR_EXPECT_TRUE(std::isfinite(a[i]));
        SR_EXPECT_TRUE(std::isfinite(b[i]));
        const float diff = std::fabs(a[i] - b[i]);
        if (!(diff <= eps)) {
            SR_EXPECT_NEAR(a[i], b[i], eps);
            break;
        }
    }
}

SR_TEST(DspParity, SanitizeFloatAllBackendsAndEdgeLengths) {
    const DspCaps caps         = QueryDspCaps();
    const uint32_t lengths[]   = {1u, 3u, 7u, 15u, 31u, 1023u};

    for (uint32_t len : lengths) {
        const std::vector<float> src = BuildEdgeVector(len);
        std::vector<float> ref(len);
        std::vector<float> sse(len);
        std::vector<float> avx(len);
        std::vector<float> disp(len);
        std::vector<float> inplace = src;

        sr::test::ResetRtAllocViolations();
        {
            sr::audio::detail::ScopedRtHotPath rt;
            SanitizeFloatScalar(src.data(), ref.data(), len);
            SanitizeFloatSse2(src.data(), sse.data(), len);
            if (caps.has_avx2) {
                SanitizeFloatAvx2(src.data(), avx.data(), len);
            }
            SanitizeFloat(src.data(), disp.data(), len);
            SanitizeFloat(inplace.data(), inplace.data(), len);
        }
        SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

        ExpectFloatArraysNear(sse, ref, 1.0e-6f);
        ExpectFloatArraysNear(disp, ref, 1.0e-6f);
        ExpectFloatArraysNear(inplace, ref, 1.0e-6f);
        if (caps.has_avx2) {
            ExpectFloatArraysNear(avx, ref, 1.0e-6f);
        }

        // Verify explicit rules on seed indices when len >= 21
        if (len >= 21u) {
            SR_EXPECT_EQ(ref[16], 0.0f);   // +qNaN -> 0
            SR_EXPECT_EQ(ref[17], 0.0f);   // -qNaN -> 0
            SR_EXPECT_EQ(ref[18], 0.0f);   // sNaN  -> 0
            SR_EXPECT_EQ(ref[19], 1.0f);   // +Inf  -> +1
            SR_EXPECT_EQ(ref[20], -1.0f);  // -Inf  -> -1
        }
    }
}

SR_TEST(DspParity, ApplyGainSoftLimitAllGainsAndContinuity) {
    const DspCaps caps       = QueryDspCaps();
    const uint32_t lengths[] = {1u, 3u, 7u, 15u, 31u, 1023u};
    const float gains[]      = {-1.0f, 0.0f, 0.5f, 1.0f, 1.5f, 2.5f, 3.0f, 4.0f, 10.0f};

    for (float g : gains) {
        for (uint32_t len : lengths) {
            const std::vector<float> src = BuildEdgeVector(len);
            std::vector<float> ref(len);
            std::vector<float> sse(len);
            std::vector<float> avx(len);
            std::vector<float> disp(len);
            std::vector<float> inplace = src;

            sr::test::ResetRtAllocViolations();
            {
                sr::audio::detail::ScopedRtHotPath rt;
                ApplyGainSoftLimitScalar(src.data(), ref.data(), len, g);
                ApplyGainSoftLimitSse2(src.data(), sse.data(), len, g);
                if (caps.has_avx2) {
                    ApplyGainSoftLimitAvx2(src.data(), avx.data(), len, g);
                }
                ApplyGainSoftLimit(src.data(), disp.data(), len, g);
                ApplyGainSoftLimit(inplace.data(), inplace.data(), len, g);
            }
            SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

            ExpectFloatArraysNear(sse, ref, 1.0e-6f);
            ExpectFloatArraysNear(disp, ref, 1.0e-6f);
            ExpectFloatArraysNear(inplace, ref, 1.0e-6f);
            if (caps.has_avx2) {
                ExpectFloatArraysNear(avx, ref, 1.0e-6f);
            }

            // Every output sample MUST be bounded in [-1.0f, +1.0f]
            for (float y : disp) {
                SR_EXPECT_TRUE(std::isfinite(y));
                SR_EXPECT_TRUE(y >= -1.0f && y <= 1.0f);
            }
        }
    }

    // Verify C^1 / C^2 soft-knee continuity at |v| = 0.75f with gain = 2.0f (x = 0.375f -> v = 0.75f)
    const float knee_in[6] = {0.374f, 0.375f, 0.376f, -0.374f, -0.375f, -0.376f};
    float knee_out[6]{};
    ApplyGainSoftLimit(knee_in, knee_out, 6u, 2.0f);

    SR_EXPECT_NEAR(knee_out[0], 0.748f, 1.0e-6);
    SR_EXPECT_NEAR(knee_out[1], 0.750f, 1.0e-6);
    // Slope at knee is 1.0: for dv = 0.002 -> y ~ 0.752 (actually slightly < 0.752 due to soft knee)
    SR_EXPECT_TRUE(knee_out[2] > 0.7519f && knee_out[2] <= 0.75201f);
    // Odd symmetry
    SR_EXPECT_NEAR(knee_out[3], -knee_out[0], 1.0e-6);
    SR_EXPECT_NEAR(knee_out[4], -knee_out[1], 1.0e-6);
    SR_EXPECT_NEAR(knee_out[5], -knee_out[2], 1.0e-6);

    // NaN gain must silence cleanly
    const float sample_in[4] = {0.5f, -0.5f, 0.25f, -0.25f};
    float nan_out[4]{1.0f, 1.0f, 1.0f, 1.0f};
    ApplyGainSoftLimit(sample_in, nan_out, 4u, std::numeric_limits<float>::quiet_NaN());
    for (float y : nan_out) {
        SR_EXPECT_EQ(y, 0.0f);
    }
}

SR_TEST(DspParity, Pcm16ConversionsAndRoundtrip) {
    const DspCaps caps       = QueryDspCaps();
    const uint32_t lengths[] = {1u, 3u, 7u, 15u, 31u, 1023u};

    for (uint32_t len : lengths) {
        std::vector<int16_t> pcm(len);
        for (uint32_t i = 0; i < len; ++i) {
            if (i == 0u) pcm[i] = -32768;
            else if (i == 1u) pcm[i] = 32767;
            else if (i == 2u) pcm[i] = 0;
            else pcm[i] = static_cast<int16_t>((static_cast<int32_t>(i * 997u) % 65536) - 32768);
        }

        std::vector<float> f_ref(len), f_sse(len), f_avx(len), f_disp(len);
        std::vector<int16_t> i_ref(len), i_sse(len), i_avx(len), i_disp(len);

        sr::test::ResetRtAllocViolations();
        {
            sr::audio::detail::ScopedRtHotPath rt;
            Pcm16ToFloatScalar(pcm.data(), f_ref.data(), len);
            Pcm16ToFloatSse2(pcm.data(), f_sse.data(), len);
            if (caps.has_avx2) {
                Pcm16ToFloatAvx2(pcm.data(), f_avx.data(), len);
            }
            Pcm16ToFloat(pcm.data(), f_disp.data(), len);

            FloatToPcm16Scalar(f_ref.data(), i_ref.data(), len);
            FloatToPcm16Sse2(f_ref.data(), i_sse.data(), len);
            if (caps.has_avx2) {
                FloatToPcm16Avx2(f_ref.data(), i_avx.data(), len);
            }
            FloatToPcm16(f_ref.data(), i_disp.data(), len);
        }
        SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

        ExpectFloatArraysNear(f_sse, f_ref, 1.0e-6f);
        ExpectFloatArraysNear(f_disp, f_ref, 1.0e-6f);
        if (caps.has_avx2) {
            ExpectFloatArraysNear(f_avx, f_ref, 1.0e-6f);
        }

        for (uint32_t i = 0; i < len; ++i) {
            SR_EXPECT_EQ(i_sse[i], i_ref[i]);
            SR_EXPECT_EQ(i_disp[i], i_ref[i]);
            if (caps.has_avx2) {
                SR_EXPECT_EQ(i_avx[i], i_ref[i]);
            }
            const int32_t rt_err = std::abs(static_cast<int32_t>(i_disp[i]) - static_cast<int32_t>(pcm[i]));
            SR_EXPECT_TRUE(rt_err <= 1);
        }
    }

    // FloatToPcm16 edge values (NaN / ±Inf / out of range)
    const std::vector<float> edge = BuildEdgeVector(31u);
    std::vector<int16_t> e_ref(31u), e_sse(31u), e_avx(31u);
    FloatToPcm16Scalar(edge.data(), e_ref.data(), 31u);
    FloatToPcm16Sse2(edge.data(), e_sse.data(), 31u);
    if (caps.has_avx2) {
        FloatToPcm16Avx2(edge.data(), e_avx.data(), 31u);
    }
    for (size_t i = 0; i < 31u; ++i) {
        SR_EXPECT_EQ(e_sse[i], e_ref[i]);
        if (caps.has_avx2) {
            SR_EXPECT_EQ(e_avx[i], e_ref[i]);
        }
    }
    SR_EXPECT_EQ(e_ref[16], static_cast<int16_t>(0));      // +NaN -> 0
    SR_EXPECT_EQ(e_ref[19], static_cast<int16_t>(32767));  // +Inf -> +32767
    SR_EXPECT_EQ(e_ref[20], static_cast<int16_t>(-32767)); // -Inf -> -32767
}

SR_TEST(DspParity, StereoToSurroundAllChannelLayouts) {
    const DspCaps caps       = QueryDspCaps();
    const uint32_t layouts[] = {1u, 2u, 4u, 6u, 8u};
    const uint32_t frames[]  = {1u, 3u, 7u, 15u, 31u, 257u};

    for (uint32_t ch : layouts) {
        for (uint32_t fc : frames) {
            std::vector<float> stereo(static_cast<size_t>(fc) * 2u);
            for (uint32_t i = 0; i < fc; ++i) {
                stereo[static_cast<size_t>(i) * 2u]      = static_cast<float>(i) * 0.01f - 0.5f;
                stereo[static_cast<size_t>(i) * 2u + 1u] = 0.5f - static_cast<float>(i) * 0.005f;
            }

            const size_t out_n = static_cast<size_t>(fc) * ch;
            std::vector<float> ref(out_n, -9.0f), sse(out_n, -9.0f), avx(out_n, -9.0f), disp(out_n, -9.0f);

            sr::test::ResetRtAllocViolations();
            {
                sr::audio::detail::ScopedRtHotPath rt;
                StereoToSurroundScalar(stereo.data(), ref.data(), fc, ch);
                StereoToSurroundSse2(stereo.data(), sse.data(), fc, ch);
                if (caps.has_avx2) {
                    StereoToSurroundAvx2(stereo.data(), avx.data(), fc, ch);
                }
                StereoToSurround(stereo.data(), disp.data(), fc, ch);
            }
            SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

            ExpectFloatArraysNear(sse, ref, 1.0e-6f);
            ExpectFloatArraysNear(disp, ref, 1.0e-6f);
            if (caps.has_avx2) {
                ExpectFloatArraysNear(avx, ref, 1.0e-6f);
            }

            if (ch >= 4u) {
                for (uint32_t f = 0; f < fc; ++f) {
                    const size_t base = static_cast<size_t>(f) * ch;
                    SR_EXPECT_EQ(disp[base], stereo[static_cast<size_t>(f) * 2u]);
                    SR_EXPECT_EQ(disp[base + 1u], stereo[static_cast<size_t>(f) * 2u + 1u]);
                    for (uint32_t c = 2u; c < ch; ++c) {
                        SR_EXPECT_EQ(disp[base + c], 0.0f);
                    }
                }
            }
        }
    }
}

SR_TEST(DspParity, SilenceAndAudioAdvanceByTheSameInputFrames) {
    // At 48 -> 44.1 kHz exactly 147 output frames consume 160 input frames.
    StereoResampler audio, silence;
    SR_REQUIRE(audio.Configure(48000u, 44100u, 32u));
    SR_REQUIRE(silence.Configure(48000u, 44100u, 32u));
    float input[192 * 2]{};
    float output[147 * 2]{};
    SR_REQUIRE_EQ(silence.PushInputFrames(input, 192u), 192u);
    input[0] = 0.5f;
    SR_REQUIRE_EQ(audio.PushInputFrames(input, 192u), 192u);
    SR_REQUIRE_EQ(silence.ReadOutputFrames(output, 147u), 147u);
    SR_REQUIRE_EQ(audio.ReadOutputFrames(output, 147u), 147u);
    SR_EXPECT_EQ(silence.AvailableInputFrames(), 32u);
    SR_EXPECT_EQ(audio.AvailableInputFrames(), silence.AvailableInputFrames());
}

SR_TEST(DspParity, HistoryCompactionKeepsExactSamplesAndResetDropsOldAudio) {
    StereoResampler stream, reference;
    SR_REQUIRE(stream.Configure(48000u, 48000u, 32u));
    SR_REQUIRE(reference.Configure(48000u, 48000u, 32u));
    constexpr uint32_t block = 479u;
    std::vector<float> input(2u * (block * 128u + 31u));
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<float>(static_cast<int>((i * 37u) % 509u) - 254) / 256.0f;
    }
    float expected[block * 2u]{}, actual[block * 2u]{};
    SR_REQUIRE_EQ(stream.PushInputFrames(input.data(), 31u), 31u);
    for (uint32_t i = 0u; i < 128u; ++i) {
        const float* base = input.data() + static_cast<size_t>(i) * block * 2u;
        reference.Reset();
        SR_REQUIRE_EQ(reference.PushInputFrames(base, block + 31u), block + 31u);
        SR_REQUIRE_EQ(reference.ReadOutputFrames(expected, block), block);
        SR_REQUIRE_EQ(stream.PushInputFrames(base + 62u, block), block);
        SR_REQUIRE_EQ(stream.ReadOutputFrames(actual, block), block);
        SR_EXPECT_EQ(std::memcmp(actual, expected, sizeof(actual)), 0);
    }
    SR_REQUIRE(stream.Configure(48000u, 48000u, 32u));
    SR_EXPECT_EQ(stream.AvailableInputFrames(), 0u);
    SR_EXPECT_EQ(stream.ReadOutputFrames(actual, block), 0u);
}

SR_TEST(DspParity, StereoResamplerRatesAndZeroSkipUnderRtTrap) {
    constexpr double kTwoPi = 6.28318530717958647692;

    // Case 1: 48 kHz -> 44.1 kHz sine wave + digital zero skip
    {
        StereoResampler rs;
        SR_REQUIRE(rs.Configure(48000u, 44100u, 32u));

        constexpr uint32_t kChunkIn  = 480u;
        constexpr uint32_t kChunks   = 20u; // 9600 input frames (200 ms)
        std::vector<float> in_buf(kChunkIn * 2u);
        std::vector<float> out_buf(1024u * 2u);

        uint32_t total_out = 0u;
        float max_l        = 0.0f;
        float max_sym_err  = 0.0f;

        sr::test::ResetRtAllocViolations();
        {
            sr::audio::detail::ScopedRtHotPath rt;
            for (uint32_t c = 0; c < kChunks; ++c) {
                for (uint32_t i = 0; i < kChunkIn; ++i) {
                    const uint32_t idx = c * kChunkIn + i;
                    const float s      = static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(idx) / 48000.0));
                    in_buf[i * 2u]     = s;
                    in_buf[i * 2u + 1] = -s;
                }
                const uint32_t pushed = rs.PushInputFrames(in_buf.data(), kChunkIn);
                SR_REQUIRE_EQ(pushed, kChunkIn);

                const uint32_t got = rs.ReadOutputFrames(out_buf.data(), 1024u, 1.0);
                total_out += got;

                // Measure after initial FIR warm-up
                if (c >= 2u) {
                    for (uint32_t i = 0; i < got; ++i) {
                        const float l = out_buf[i * 2u];
                        const float r = out_buf[i * 2u + 1u];
                        SR_EXPECT_TRUE(std::isfinite(l) && std::isfinite(r));
                        if (std::fabs(l) > max_l) max_l = std::fabs(l);
                        const float sym = std::fabs(l + r);
                        if (sym > max_sym_err) max_sym_err = sym;
                    }
                }
            }
        }
        SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

        // Expected steady-state output ~ (9600 - 32) * 44100 / 48000 = ~8790 frames
        SR_EXPECT_TRUE(total_out >= 8750u && total_out <= 8840u);
        SR_EXPECT_NEAR(max_l, 1.0, 0.03);
        SR_EXPECT_TRUE(max_sym_err < 1.0e-4f);

        // Digital-zero skip fast path under RT trap
        rs.Reset();
        std::fill(in_buf.begin(), in_buf.end(), 0.0f);
        uint32_t zero_out_frames = 0u;

        sr::test::ResetRtAllocViolations();
        {
            sr::audio::detail::ScopedRtHotPath rt;
            for (uint32_t c = 0; c < 10u; ++c) {
                SR_REQUIRE_EQ(rs.PushInputFrames(in_buf.data(), kChunkIn), kChunkIn);
                std::fill(out_buf.begin(), out_buf.end(), 123.0f);
                const uint32_t got = rs.ReadOutputFrames(out_buf.data(), 1024u, 1.0);
                zero_out_frames += got;
                for (uint32_t i = 0; i < got * 2u; ++i) {
                    SR_EXPECT_EQ(out_buf[i], 0.0f);
                }
            }
        }
        SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);
        // 4800 in -> ~4380 out @ 44.1/48
        SR_EXPECT_TRUE(zero_out_frames >= 4340u && zero_out_frames <= 4420u);
    }

    // Case 2: 44.1 kHz -> 48 kHz upsampling under RT trap
    {
        StereoResampler rs;
        SR_REQUIRE(rs.Configure(44100u, 48000u, 32u));

        constexpr uint32_t kChunkIn = 441u;
        std::vector<float> in_buf(kChunkIn * 2u);
        std::vector<float> out_buf(1024u * 2u);

        uint32_t total_out = 0u;
        float max_amp      = 0.0f;

        sr::test::ResetRtAllocViolations();
        {
            sr::audio::detail::ScopedRtHotPath rt;
            for (uint32_t c = 0; c < 20u; ++c) {
                for (uint32_t i = 0; i < kChunkIn; ++i) {
                    const uint32_t idx = c * kChunkIn + i;
                    const float s      = static_cast<float>(std::sin(kTwoPi * 440.0 * static_cast<double>(idx) / 44100.0));
                    in_buf[i * 2u]     = s;
                    in_buf[i * 2u + 1] = s;
                }
                SR_REQUIRE_EQ(rs.PushInputFrames(in_buf.data(), kChunkIn), kChunkIn);
                const uint32_t got = rs.ReadOutputFrames(out_buf.data(), 1024u, 1.0);
                total_out += got;
                if (c >= 2u) {
                    for (uint32_t i = 0; i < got * 2u; ++i) {
                        if (std::fabs(out_buf[i]) > max_amp) max_amp = std::fabs(out_buf[i]);
                    }
                }
            }
        }
        SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);
        // 8820 in -> ~9565 out @ 48/44.1
        SR_EXPECT_TRUE(total_out >= 9500u && total_out <= 9620u);
        SR_EXPECT_NEAR(max_amp, 1.0, 0.03);
    }

    // Case 3: AdvanceMuted advances phase & consumes input identically to ReadOutputFrames under RT trap
    {
        StereoResampler rs_real, rs_muted;
        SR_REQUIRE(rs_real.Configure(48000u, 44100u, 32u));
        SR_REQUIRE(rs_muted.Configure(48000u, 44100u, 32u));
        std::vector<float> in_buf(480u * 2u, 0.25f);
        std::vector<float> out_buf(512u * 2u, 0.0f);

        sr::test::ResetRtAllocViolations();
        {
            sr::audio::detail::ScopedRtHotPath rt;
            for (int c = 0; c < 10; ++c) {
                SR_REQUIRE_EQ(rs_real.PushInputFrames(in_buf.data(), 480u), 480u);
                SR_REQUIRE_EQ(rs_muted.PushInputFrames(in_buf.data(), 480u), 480u);
                const uint32_t g1 = rs_real.ReadOutputFrames(out_buf.data(), 441u, 1.001);
                const uint32_t g2 = rs_muted.AdvanceMuted(441u, 1.001);
                SR_EXPECT_EQ(g1, g2);
                SR_EXPECT_EQ(rs_real.AvailableInputFrames(), rs_muted.AvailableInputFrames());
            }
        }
        SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);
    }
}

} // namespace
