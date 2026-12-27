#include "sr_test_kit.hpp"

#include "sr_audio_capi.h"
#include "sr_audio/dsp.hpp"
#include "sr_audio/engine.hpp"
#include "internal/rt_assert.hpp"
#include "realtime/audio_timing.hpp"
#include "realtime/capture_fanout.hpp"
#include "realtime/mirror_engine.hpp"
#include "realtime/rt_packet_pool.hpp"
#include "realtime/rt_param_block.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace sr::test {
void     ResetRtAllocViolations() noexcept;
uint64_t GetRtAllocViolations() noexcept;
void     SetRtAllocTrapLogging(bool enabled) noexcept;
} // namespace sr::test

namespace {

using namespace sr::audio;
using namespace sr::audio::dsp;
using namespace sr::audio::rt;

// ============================================================================
// 1. Positive Control: Prove RT Allocation Trap catches operator new on RT path
// ============================================================================
SR_TEST(RingAndRt, RtAllocTrapPositiveControl) {
    sr::test::ResetRtAllocViolations();
    sr::test::SetRtAllocTrapLogging(false);

    {
        sr::audio::detail::ScopedRtHotPath rt;
        int* volatile p = new int(42);
        delete p;
    }

    sr::test::SetRtAllocTrapLogging(true);
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 1ULL);
    sr::test::ResetRtAllocViolations();
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);
}

// ============================================================================
// 2. Multi-Threaded SPSC Ring Stress Test (1,000,000 items, zero RT allocs)
// ============================================================================
struct SpscStressCtx {
    SpscRing<uint64_t, 64> ring;
    uint64_t               total_items = 1000000ULL;
    std::atomic<uint64_t>  errors{0u};
    std::atomic<uint64_t>  consumed{0u};
};

DWORD WINAPI SpscProducerProc(void* param) noexcept {
    auto* ctx = static_cast<SpscStressCtx*>(param);
    sr::audio::detail::ScopedRtHotPath rt;
    for (uint64_t i = 0; i < ctx->total_items; ++i) {
        while (!ctx->ring.TryPush(i)) {
            YieldProcessor();
        }
    }
    return 0u;
}

DWORD WINAPI SpscConsumerProc(void* param) noexcept {
    auto* ctx = static_cast<SpscStressCtx*>(param);
    sr::audio::detail::ScopedRtHotPath rt;
    uint64_t expected = 0u;
    while (expected < ctx->total_items) {
        uint64_t val = 0u;
        if (ctx->ring.TryPop(val)) {
            if (val != expected) {
                ctx->errors.fetch_add(1u, std::memory_order_relaxed);
            }
            ++expected;
        } else {
            YieldProcessor();
        }
    }
    ctx->consumed.store(expected, std::memory_order_release);
    return 0u;
}

SR_TEST(RingAndRt, SpscRingOneMillionStressUnderRtTrap) {
    SpscStressCtx ctx{};
    sr::test::ResetRtAllocViolations();

    HANDLE prod = CreateThread(nullptr, 0u, SpscProducerProc, &ctx, 0u, nullptr);
    HANDLE cons = CreateThread(nullptr, 0u, SpscConsumerProc, &ctx, 0u, nullptr);
    SR_REQUIRE(prod != nullptr && cons != nullptr);

    HANDLE handles[2] = {prod, cons};
    SR_REQUIRE_EQ(WaitForMultipleObjects(2u, handles, TRUE, 15000u), static_cast<DWORD>(WAIT_OBJECT_0));
    CloseHandle(prod);
    CloseHandle(cons);

    SR_EXPECT_EQ(ctx.errors.load(), 0ULL);
    SR_EXPECT_EQ(ctx.consumed.load(), ctx.total_items);
    SR_EXPECT_TRUE(ctx.ring.Empty());
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);
}

// ============================================================================
// 3. RtPacketPool Acquire / Retain / Release Concurrency Stress (1-to-2 fanout)
// ============================================================================
struct PoolStressCtx {
    RtPacketPool               pool;
    SpscRing<RtPacketDesc, 64> rings[2];
    uint32_t                   total_packets = 100000u;
    std::atomic<uint32_t>      consumer_ok[2]{{0u}, {0u}};
    std::atomic<uint32_t>      consumer_err[2]{{0u}, {0u}};
};

struct PoolConsumerArg {
    PoolStressCtx* ctx = nullptr;
    uint32_t       idx = 0u;
};

DWORD WINAPI PoolProducerProc(void* param) noexcept {
    auto* ctx = static_cast<PoolStressCtx*>(param);
    sr::audio::detail::ScopedRtHotPath rt;

    for (uint32_t seq = 0; seq < ctx->total_packets; ++seq) {
        uint32_t slot = kInvalidPacketSlot;
        while ((slot = ctx->pool.Acquire(1u)) == kInvalidPacketSlot) {
            YieldProcessor();
        }

        RtAudioPacket* pkt = ctx->pool.Packet(slot);
        pkt->frame_count   = 16u;
        pkt->sample_rate   = 48000u;
        pkt->qpc_timestamp = static_cast<uint64_t>(seq);
        const float marker = static_cast<float>(seq & 0xFFFFu);
        pkt->samples[0]    = marker;
        pkt->samples[31]   = -marker;

        RtPacketDesc desc{};
        desc.slot_index    = slot;
        desc.frame_count   = 16u;
        desc.sample_rate   = 48000u;
        desc.qpc_timestamp = static_cast<uint64_t>(seq);

        // Fan out to both consumers with retain-before-push
        for (uint32_t c = 0; c < 2u; ++c) {
            ctx->pool.Retain(slot);
            while (!ctx->rings[c].TryPush(desc)) {
                YieldProcessor();
            }
        }
        // Release producer ownership ref
        ctx->pool.Release(slot);
    }
    return 0u;
}

DWORD WINAPI PoolConsumerProc(void* param) noexcept {
    auto* arg = static_cast<PoolConsumerArg*>(param);
    auto* ctx = arg->ctx;
    const uint32_t c = arg->idx;

    sr::audio::detail::ScopedRtHotPath rt;
    uint32_t seen = 0u;
    while (seen < ctx->total_packets) {
        RtPacketDesc desc{};
        if (ctx->rings[c].TryPop(desc)) {
            const RtAudioPacket* pkt = ctx->pool.Packet(desc.slot_index);
            const float expected     = static_cast<float>(seen & 0xFFFFu);
            if (!pkt || desc.qpc_timestamp != seen || pkt->samples[0] != expected || pkt->samples[31] != -expected) {
                ctx->consumer_err[c].fetch_add(1u, std::memory_order_relaxed);
            } else {
                ctx->consumer_ok[c].fetch_add(1u, std::memory_order_relaxed);
            }
            ctx->pool.Release(desc.slot_index);
            ++seen;
        } else {
            YieldProcessor();
        }
    }
    return 0u;
}

SR_TEST(RingAndRt, RtPacketPoolFanoutConcurrencyStress) {
    PoolStressCtx ctx{};
    SR_REQUIRE(ctx.pool.Initialize());
    SR_EXPECT_EQ(ctx.pool.FreeCount(), kPacketPoolSlots);

    PoolConsumerArg arg0{&ctx, 0u};
    PoolConsumerArg arg1{&ctx, 1u};

    sr::test::ResetRtAllocViolations();

    HANDLE t_prod = CreateThread(nullptr, 0u, PoolProducerProc, &ctx, 0u, nullptr);
    HANDLE t_c0   = CreateThread(nullptr, 0u, PoolConsumerProc, &arg0, 0u, nullptr);
    HANDLE t_c1   = CreateThread(nullptr, 0u, PoolConsumerProc, &arg1, 0u, nullptr);
    SR_REQUIRE(t_prod != nullptr && t_c0 != nullptr && t_c1 != nullptr);

    HANDLE all[3] = {t_prod, t_c0, t_c1};
    SR_REQUIRE_EQ(WaitForMultipleObjects(3u, all, TRUE, 15000u), static_cast<DWORD>(WAIT_OBJECT_0));
    CloseHandle(t_prod);
    CloseHandle(t_c0);
    CloseHandle(t_c1);

    SR_EXPECT_EQ(ctx.consumer_ok[0].load(), ctx.total_packets);
    SR_EXPECT_EQ(ctx.consumer_ok[1].load(), ctx.total_packets);
    SR_EXPECT_EQ(ctx.consumer_err[0].load(), 0u);
    SR_EXPECT_EQ(ctx.consumer_err[1].load(), 0u);
    SR_EXPECT_EQ(ctx.pool.FreeCount(), kPacketPoolSlots);
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

    ctx.pool.Shutdown();
}

// ============================================================================
// 4. RtParamBlock Atomic Packing & 5 ms DezipperRamp Smoothness
// ============================================================================
SR_TEST(RingAndRt, StalledSinkCannotStarveLiveOutput) {
    RtPacketPool pool;
    SR_REQUIRE(pool.Initialize());
    SinkPacketRing stalled, live;
    uint32_t delivered = 0u;
    {
        sr::audio::detail::ScopedRtHotPath rt;
        for (uint32_t i = 0; i < kPacketPoolSlots * 10u; ++i) {
            const auto slot = pool.Acquire();
            if (slot == kInvalidPacketSlot) break;
            RtPacketDesc packet{};
            packet.slot_index = slot;
            const bool reserve = pool.FreeCount() < kPacketReserve;
            stalled.Enqueue(pool, packet, reserve);
            live.Enqueue(pool, packet, reserve);
            pool.Release(slot);
            if (live.TryPop(packet)) {
                ++delivered;
                pool.Release(packet.slot_index);
            }
        }
    }
    SR_EXPECT_EQ(delivered, kPacketPoolSlots * 10u);
    SR_EXPECT_TRUE(stalled.ApproxCount() > 0u);
    RtPacketDesc packet{};
    while (stalled.TryPop(packet)) pool.Release(packet.slot_index);
    SR_EXPECT_EQ(pool.FreeCount(), kPacketPoolSlots);
}

SR_TEST(RingAndRt, StaggeredStallsDoNotExhaustSharedPackets) {
    RtPacketPool pool;
    SR_REQUIRE(pool.Initialize());
    SinkPacketRing rings[16];
    uint32_t delivered = 0u;
    constexpr uint32_t total = 16u * kPacketPoolSlots;
    {
        sr::audio::detail::ScopedRtHotPath rt;
        for (uint32_t i = 0; i < total; ++i) {
            const auto slot = pool.Acquire();
            if (slot == kInvalidPacketSlot) break;
            RtPacketDesc packet{};
            packet.slot_index = slot;
            packet.qpc_timestamp = i;
            const bool reserve = pool.FreeCount() < kPacketReserve;
            for (auto& ring : rings) ring.Enqueue(pool, packet, reserve);
            pool.Release(slot);
            // One more sink stalls each round, so their old packets are disjoint.
            for (uint32_t j = 0u; j < 16u; ++j) {
                if (j != 15u && j <= i / kPacketPoolSlots) continue;
                if (rings[j].TryPop(packet)) {
                    if (j == 15u && packet.qpc_timestamp == i) ++delivered;
                    pool.Release(packet.slot_index);
                }
            }
        }
    }
    std::printf("Live output delivered %u/%u packets\n", delivered, total);
    SR_EXPECT_EQ(delivered, total);
    for (auto& ring : rings) {
        RtPacketDesc d{};
        while (ring.TryPop(d)) pool.Release(d.slot_index);
    }
    SR_EXPECT_EQ(pool.FreeCount(), kPacketPoolSlots);
}

SR_TEST(RingAndRt, PublishingWaitsForOldReaderAndAllowsTableReuse) {
    CaptureFanout<uint32_t> fanout;
    fanout.Publish(123u);
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::thread writer;
    {
        const auto read = fanout.Read();
        writer = std::thread([&] {
            started.store(true);
            for (uint32_t i = 0u; i < 1000u; ++i) fanout.Publish(i);
            finished.store(true);
        });
        while (!started.load()) ::Sleep(1);
        ::Sleep(250); // Hold the previous snapshot past the former 200 ms timeout.
        SR_EXPECT_FALSE(finished.load());
        SR_EXPECT_EQ(read.Get(), 123u);
    }
    writer.join();
    SR_EXPECT_TRUE(finished.load());
    {
        sr::audio::detail::ScopedRtHotPath rt;
        const auto read = fanout.Read();
        SR_EXPECT_EQ(read.Get(), 999u);
    }
}

SR_TEST(RingAndRt, MirrorStopWhileEndpointsAreUnavailable) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    MirrorEngine engine(45u);
    MirrorSpec spec{};
    spec.target_pid = ::GetCurrentProcessId();
    spec.include_tree = true;
    for (unsigned i = 0; i < 4; ++i) {
        uint64_t a = 0u, b = 0u;
        spec.target_device_id = L"MiniTest-absent-A";
        SR_REQUIRE_EQ(engine.StartMirror(spec, a), Status::Ok);
        spec.target_device_id = L"MiniTest-absent-B";
        SR_REQUIRE_EQ(engine.StartMirror(spec, b), Status::Ok);
        SR_EXPECT_EQ(engine.ActiveMirrorCount(), 2u);
        if (i == 0u) {
            MirrorStats stats{};
            const auto until = ::GetTickCount64() + 2000u;
            do {
                SR_REQUIRE_EQ(engine.GetMirrorStats(a, stats), Status::Ok);
                if (stats.state == SR_MIRROR_STATE_FAULTED) break;
                ::Sleep(5);
            } while (::GetTickCount64() < until);
            SR_EXPECT_EQ(stats.state, static_cast<uint32_t>(SR_MIRROR_STATE_FAULTED));
        }
        engine.StopMirror(a);
        SR_EXPECT_EQ(engine.ActiveMirrorCount(), 1u);
        engine.NotifyPowerResume();
        if (i % 2u == 0u) engine.StopMirror(b);
        else engine.StopAll();
        SR_EXPECT_EQ(engine.ActiveMirrorCount(), 0u);
    }
}

SR_TEST(RingAndRt, RtParamBlockAndDezipperSmoothness) {
    RtParamBlock block(1.0f, false, 0u);

    const float test_gains[] = {0.0f, 0.5f, 1.0f, 1.75f, 2.5f, 3.0f, 3.95f};
    uint32_t prev_seq        = block.Load().seq;

    sr::test::ResetRtAllocViolations();
    {
        sr::audio::detail::ScopedRtHotPath rt;
        for (float g : test_gains) {
            block.UpdateGainMute(g, false);
            const auto s1 = block.Load();
            SR_EXPECT_NEAR(s1.gain, g, 1.0e-3);
            SR_EXPECT_FALSE(s1.muted);
            SR_EXPECT_TRUE(s1.seq > prev_seq);
            prev_seq = s1.seq;

            block.UpdateLeadFrames(12345u);
            const auto s2 = block.Load();
            SR_EXPECT_NEAR(s2.gain, g, 1.0e-3);
            SR_EXPECT_EQ(s2.lead_frames, static_cast<uint16_t>(12345u));
            SR_EXPECT_TRUE(s2.seq > prev_seq);
            prev_seq = s2.seq;

            block.UpdateGainMute(g, true);
            const auto s3 = block.Load();
            SR_EXPECT_TRUE(s3.muted);
            SR_EXPECT_EQ(s3.EffectiveGain(), 0.0f);
            SR_EXPECT_EQ(s3.lead_frames, static_cast<uint16_t>(12345u));
            prev_seq = s3.seq;
        }
    }
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

    // 5 ms de-zipper ramp smoothness at 48 kHz (240 frames)
    DezipperRamp ramp;
    ramp.Configure(48000u, 0.0f, 5.0f);
    SR_EXPECT_EQ(ramp.RampFrames(), 240u);

    constexpr uint32_t kFrames = 320u;
    std::vector<float> src(kFrames * 2u, 0.5f);
    std::vector<float> dst(kFrames * 2u, 0.0f);

    sr::test::ResetRtAllocViolations();
    {
        sr::audio::detail::ScopedRtHotPath rt;
        ramp.SetTarget(1.0f);
        SR_EXPECT_TRUE(ramp.IsRamping());
        ramp.ApplyToStereo(src.data(), dst.data(), kFrames);
        SR_EXPECT_FALSE(ramp.IsRamping());
    }
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

    // Verify strictly smooth monotonic rise from ~0.0 to 0.5 with tiny per-frame step
    float prev = 0.0f;
    for (uint32_t f = 0; f < kFrames; ++f) {
        const float l = dst[f * 2u];
        const float r = dst[f * 2u + 1u];
        SR_EXPECT_NEAR(l, r, 1.0e-6);
        SR_EXPECT_TRUE(l >= prev - 1.0e-6f);
        SR_EXPECT_TRUE((l - prev) <= 0.005f); // 0.5 / 240 = 0.00208 per frame
        prev = l;
    }
    SR_EXPECT_NEAR(dst[(kFrames - 1u) * 2u], 0.5, 1.0e-5);
}

// ============================================================================
// 5. AudioClockReader, AudioDriftController & MirrorSyncCluster
// ============================================================================
SR_TEST(RingAndRt, ReplugPublishesCompensationToExistingSinks) {
    RtParamBlock first(0.5f, true), second, third;
    MirrorSyncCluster cluster(45u);
    cluster.RegisterSink(1u, 10.0, 44100u, &first);
    cluster.RegisterSink(2u, 40.0, 96000u, &second);
    SR_EXPECT_EQ(first.Load().lead_frames, uint16_t{1323u});
    cluster.RegisterSink(3u, 100.0, 48000u, &third);
    SR_EXPECT_EQ(second.Load().lead_frames, uint16_t{1440u});
    cluster.UnregisterSink(3u);
    SR_EXPECT_EQ(second.Load().lead_frames, uint16_t{0u});
    cluster.UnregisterSink(2u);
    SR_EXPECT_EQ(first.Load().lead_frames, uint16_t{0u});
    cluster.RegisterSink(2u, 20.0, 48000u, &second);
    SR_EXPECT_EQ(first.Load().lead_frames, uint16_t{441u});
    SR_EXPECT_TRUE(first.Load().muted);
    SR_EXPECT_EQ(first.Load().gain, 0.5f);
    cluster.SetSpreadMs(0u);
    SR_EXPECT_EQ(first.Load().lead_frames, uint16_t{0u});
}

SR_TEST(RingAndRt, TimingDriftAndSyncCluster) {
    // Clock reader: 40 ms settle ignore & backwards-position rebase guard
    AudioClockReader reader;
    reader.Reset(40u);

    const int64_t q0 = 1000000LL;
    double dev_ms    = 0.0;
    double wall_ms   = 0.0;

    SR_EXPECT_FALSE(reader.UpdateRaw(0u, 48000u, q0, dev_ms, wall_ms));
    SR_EXPECT_FALSE(reader.UpdateRaw(480u, 48000u, q0 + MsToQpc(10.0), dev_ms, wall_ms));
    SR_EXPECT_FALSE(reader.UpdateRaw(1680u, 48000u, q0 + MsToQpc(35.0), dev_ms, wall_ms));
    SR_EXPECT_TRUE(reader.UpdateRaw(2400u, 48000u, q0 + MsToQpc(50.0), dev_ms, wall_ms));
    SR_EXPECT_NEAR(dev_ms, 50.0, 0.1);
    SR_EXPECT_NEAR(wall_ms, 50.0, 0.5);
    SR_EXPECT_EQ(reader.RebaseCount(), 0u);

    // Backwards jump triggers rebase and restarts 40 ms settle window
    SR_EXPECT_FALSE(reader.UpdateRaw(100u, 48000u, q0 + MsToQpc(60.0), dev_ms, wall_ms));
    SR_EXPECT_EQ(reader.RebaseCount(), 1u);
    SR_EXPECT_FALSE(reader.UpdateRaw(580u, 48000u, q0 + MsToQpc(70.0), dev_ms, wall_ms));
    SR_EXPECT_TRUE(reader.UpdateRaw(2500u, 48000u, q0 + MsToQpc(110.0), dev_ms, wall_ms));
    SR_EXPECT_NEAR(dev_ms, 50.0, 0.1);

    // Drift PI controller bounds & slew limiting under RT trap
    AudioDriftController drift;
    drift.Reset();

    sr::test::ResetRtAllocViolations();
    {
        sr::audio::detail::ScopedRtHotPath rt;
        // Normal moderate error (+5 ms): bounded within ±0.35%
        for (int i = 0; i < 200; ++i) {
            const double prev_r = drift.Ratio();
            const double r      = drift.Update(29.0, 24.0, 0.01);
            SR_EXPECT_TRUE(std::fabs(r - prev_r) <= 0.00051);
            SR_EXPECT_TRUE(r >= 1.0 - AudioDriftController::kMaxNormalDeviation - 1.0e-9);
            SR_EXPECT_TRUE(r <= 1.0 + AudioDriftController::kMaxNormalDeviation + 1.0e-9);
        }

        // Large error (+30 ms): fast-converge mode engages up to ±0.55%
        for (int i = 0; i < 300; ++i) {
            const double r = drift.Update(54.0, 24.0, 0.01);
            SR_EXPECT_TRUE(r >= 1.0 - AudioDriftController::kMaxFastDeviation - 1.0e-9);
            SR_EXPECT_TRUE(r <= 1.0 + AudioDriftController::kMaxFastDeviation + 1.0e-9);
        }
        SR_EXPECT_TRUE(drift.Ratio() > 1.0 + AudioDriftController::kMaxNormalDeviation);

        // 100 Hz ±5 ms capture-vs-render beat sawtooth around target stays suppressed near 1.0
        drift.Reset();
        for (int i = 0; i < 300; ++i) {
            const double sawtooth = ((i % 3) - 1) * 4.5; // -4.5, 0, +4.5 ms at ~111 Hz (dt=3ms)
            const double r = drift.Update(24.0 + sawtooth, 24.0, 0.003);
            if (i > 100) {
                SR_EXPECT_NEAR(r, 1.0, 0.0005);
            }
        }
    }
    SR_EXPECT_EQ(sr::test::GetRtAllocViolations(), 0ULL);

    // MirrorSyncCluster 0..80 ms spread alignment
    MirrorSyncCluster cluster(45u);
    SR_EXPECT_EQ(cluster.SpreadMs(), 45u);
    cluster.SetSpreadMs(120u);
    SR_EXPECT_EQ(cluster.SpreadMs(), 80u);
    cluster.SetSpreadMs(45u);

    cluster.RegisterSink(1u, 10.0, 48000u);
    cluster.RegisterSink(2u, 40.0, 48000u);
    // Sink 1 needs +30 ms = 1440 frames at 48 kHz; Sink 2 needs 0
    SR_EXPECT_EQ(cluster.ComputeLeadFrames(1u), static_cast<uint16_t>(1440u));
    SR_EXPECT_EQ(cluster.ComputeLeadFrames(2u), static_cast<uint16_t>(0u));

    // Adding a 150 ms Bluetooth sink is clamped to min(10) + spread(45) = 55 ms -> Sink 1 gets +45 ms = 2160 frames
    cluster.RegisterSink(3u, 150.0, 48000u);
    SR_EXPECT_EQ(cluster.ComputeLeadFrames(1u), static_cast<uint16_t>(2160u));
    SR_EXPECT_EQ(cluster.ComputeLeadFrames(3u), static_cast<uint16_t>(0u));
}

// ============================================================================
// 6. ABI Query & AudioEngine Lifecycle Smoke Test
// ============================================================================
SR_TEST(RingAndRt, AbiQueryAndAudioEngineSmoke) {
    SrAbiInfo bad_info{};
    bad_info.struct_size = 4u;
    SR_EXPECT_EQ(sr_abi_query(&bad_info), SR_ERR_ABI_MISMATCH);
    SR_EXPECT_EQ(sr_abi_query(nullptr), SR_ERR_INVALID_ARG);

    SrAbiInfo info{};
    info.struct_size = sizeof(SrAbiInfo);
    SR_REQUIRE_EQ(sr_abi_query(&info), SR_OK);
    SR_EXPECT_EQ(info.abi_version, SR_AUDIO_ABI_VERSION);
    SR_EXPECT_TRUE(info.os_build > 0u);

    EngineConfig cfg{};
    cfg.include_system_sounds  = true;
    cfg.watch_sessions_on_idle = false;
    cfg.sync_cluster_ms        = 45u;

    std::unique_ptr<AudioEngine> engine;
    const Status st = AudioEngine::Create(cfg, engine);
    SR_REQUIRE_EQ(st, Status::Ok);
    SR_REQUIRE(engine != nullptr);

    const SnapshotPtr snap = engine->LatestSnapshot();
    SR_REQUIRE(static_cast<bool>(snap));

    const float peak = engine->ReadPeak(snap->generation, 0u);
    SR_EXPECT_TRUE(std::isfinite(peak));
    SR_EXPECT_TRUE(peak >= 0.0f && peak <= 1.0f);

    SR_EXPECT_EQ(engine->ActiveMirrorCount(), 0u);
    engine.reset();
}

} // namespace
