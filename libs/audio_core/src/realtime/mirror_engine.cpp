#include "mirror_engine.hpp"

#if !defined(SR_AUDIO_ENABLE_RT_MIRROR) || (SR_AUDIO_ENABLE_RT_MIRROR == 0)

namespace sr::audio::rt {

struct MirrorEngine::Impl {};

MirrorEngine::MirrorEngine(uint32_t) noexcept {}
MirrorEngine::~MirrorEngine() noexcept = default;

Status MirrorEngine::StartMirror(const MirrorSpec&, uint64_t& out_mirror_id) noexcept {
    out_mirror_id = 0u;
    return Status::NotSupported;
}

Status MirrorEngine::UpdateMirrorGain(uint64_t, float, bool) noexcept {
    return Status::NotSupported;
}

Status MirrorEngine::GetMirrorStats(uint64_t, MirrorStats& out_stats) const noexcept {
    out_stats = MirrorStats{};
    return Status::NotSupported;
}

void MirrorEngine::StopMirror(uint64_t) noexcept {}
void MirrorEngine::StopAll() noexcept {}
uint32_t MirrorEngine::ActiveMirrorCount() const noexcept { return 0u; }
void MirrorEngine::SetSyncClusterSpreadMs(uint32_t) noexcept {}
void MirrorEngine::NotifyPowerResume() noexcept {}
void MirrorEngine::InvalidateEndpointProbeCache(std::wstring_view) noexcept {}
bool MirrorEngine::IsProcessLoopbackSupported() noexcept { return false; }

} // namespace sr::audio::rt

#else

#include "audio_timing.hpp"
#include "capture_fanout.hpp"
#include "process_loopback.hpp"
#include "rt_packet_pool.hpp"
#include "rt_param_block.hpp"
#include "shared_audio_buffers.hpp"
#include "sr_audio/dsp.hpp"
#include "../internal/rt_assert.hpp"

#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <malloc.h>
#include <new>
#include <string>
#include <vector>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <windows.h>

namespace sr::audio::rt {

namespace {

inline constexpr uint32_t kMaxSinksPerCapture  = 16u;
inline constexpr double   kSilenceAutoStopMs   = 500.0;
inline constexpr double   kStalenessTrimMs     = 120.0;
inline constexpr double   kBaseTargetFillMs    = 24.0;

struct alignas(64) RenderScratchBuffers {
    alignas(32) float   resampled[kMaxPacketFrames * 2u]{};
    alignas(32) float   gained[kMaxPacketFrames * 2u]{};
    alignas(32) float   surround[kMaxPacketFrames * 8u]{};
    alignas(32) int16_t pcm16[kMaxPacketFrames * 2u]{};
};

struct CaptureSession;

struct RenderSink {
    uint64_t        mirror_id     = 0u;
    uint64_t        endpoint_hash = 0u;
    std::wstring    device_id;
    CaptureSession* capture       = nullptr;
    MirrorSyncCluster* sync_cluster = nullptr;

    SinkPacketRing                  ring;
    RtParamBlock                    params;
    dsp::StereoResampler            resampler;
    DezipperRamp                    ramp;
    AudioDriftController            drift;
    AudioClockReader                clock_reader;
    RenderScratchBuffers*           scratch = nullptr;

    HANDLE stop_event    = nullptr;
    HANDLE data_event    = nullptr;
    HANDLE render_event  = nullptr;
    HANDLE recover_event = nullptr;
    HANDLE thread        = nullptr;

    std::atomic<bool>     consumer_sleeping{true};
    std::atomic<uint64_t> frames_captured{0u};
    std::atomic<uint64_t> frames_rendered{0u};
    std::atomic<uint32_t> underruns{0u};
    std::atomic<uint32_t> overruns{0u};
    std::atomic<uint32_t> drift_ratio_bits{std::bit_cast<uint32_t>(1.0f)};
    std::atomic<uint32_t> latency_ms_bits{std::bit_cast<uint32_t>(0.0f)};
    std::atomic<int32_t>  last_hr{S_OK};
    std::atomic<uint32_t> state{SR_MIRROR_STATE_STARTING};

    RenderSink() noexcept = default;
    ~RenderSink() noexcept {
        if (scratch) {
            _aligned_free(scratch);
            scratch = nullptr;
        }
        if (stop_event) CloseHandle(stop_event);
        if (data_event) CloseHandle(data_event);
        if (render_event) CloseHandle(render_event);
        if (recover_event) CloseHandle(recover_event);
        if (thread) CloseHandle(thread);
    }

    RenderSink(const RenderSink&) = delete;
    RenderSink& operator=(const RenderSink&) = delete;
};

struct SinkFanoutTable {
    uint32_t    count = 0u;
    RenderSink* sinks[kMaxSinksPerCapture]{};
    uint64_t    endpoint_hashes[kMaxSinksPerCapture]{};
};

struct CaptureSession {
    uint32_t target_pid   = 0u;
    bool     include_tree = true;

    RtPacketPool packet_pool;

    CaptureFanout<SinkFanoutTable> fanout;
    std::atomic<int32_t>  last_capture_hr{S_OK};

    HANDLE stop_event      = nullptr;
    HANDLE capture_event   = nullptr;
    HANDLE recover_event   = nullptr;
    HANDLE init_done_event = nullptr;
    HANDLE thread          = nullptr;
    Status init_status     = Status::Ok;

    // Control-plane list of owned RenderSinks (protected by MirrorEngine::Impl::lock)
    std::vector<RenderSink*> owned_sinks;

    CaptureSession() noexcept = default;
    ~CaptureSession() noexcept {
        if (stop_event) CloseHandle(stop_event);
        if (capture_event) CloseHandle(capture_event);
        if (recover_event) CloseHandle(recover_event);
        if (init_done_event) CloseHandle(init_done_event);
        if (thread) CloseHandle(thread);
    }

    CaptureSession(const CaptureSession&) = delete;
    CaptureSession& operator=(const CaptureSession&) = delete;
};

void FormatMirrorMutexName(uint32_t pid, wchar_t (&out_buf)[64]) noexcept {
    static constexpr wchar_t kPrefix[] = L"Local\\SonicRoute.AudioMirror.";
    constexpr size_t kPrefixLen        = (sizeof(kPrefix) / sizeof(wchar_t)) - 1u;
    std::memcpy(out_buf, kPrefix, kPrefixLen * sizeof(wchar_t));

    char ascii[16]{};
    auto res = std::to_chars(ascii, ascii + sizeof(ascii), pid);
    size_t pos = kPrefixLen;
    for (const char* p = ascii; p < res.ptr && pos + 1u < 64u; ++p) {
        out_buf[pos++] = static_cast<wchar_t>(*p);
    }
    out_buf[pos] = L'\0';
}

bool HasAudibleSignal(const float* stereo_samples, uint32_t frame_count) noexcept {
    constexpr float kNoiseFloor = 1.0e-7f;
    const size_t n              = static_cast<size_t>(frame_count) * 2u;
    for (size_t i = 0; i < n; ++i) {
        if (std::fabs(stereo_samples[i]) > kNoiseFloor) {
            return true;
        }
    }
    return false;
}

void DrainSinkRingToPool(RenderSink* sink) noexcept {
    if (!sink || !sink->capture) {
        return;
    }
    RtPacketDesc desc{};
    while (sink->ring.TryPop(desc)) {
        sink->capture->packet_pool.Release(desc.slot_index);
    }
}

void PublishFanoutTable(CaptureSession* cap) noexcept {
    SinkFanoutTable tbl{};

    // MirrorAliasPolicy: deduplicate identical endpoint_hash within the same capture fanout table
    for (RenderSink* s : cap->owned_sinks) {
        if (!s || tbl.count >= kMaxSinksPerCapture) {
            continue;
        }
        bool dup = false;
        for (uint32_t k = 0; k < tbl.count; ++k) {
            if (tbl.endpoint_hashes[k] == s->endpoint_hash) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            tbl.sinks[tbl.count]           = s;
            tbl.endpoint_hashes[tbl.count] = s->endpoint_hash;
            ++tbl.count;
        }
    }

    cap->fanout.Publish(tbl);
}

void UpdateClusterLeadFramesLocked(CaptureSession* cap, MirrorSyncCluster* cluster) noexcept {
    if (!cap || !cluster) {
        return;
    }
    for (RenderSink* s : cap->owned_sinks) {
        if (s) {
            const uint16_t lead = cluster->ComputeLeadFrames(s->mirror_id);
            s->params.UpdateLeadFrames(lead);
        }
    }
}

// ============================================================================
// Capture Worker Thread (per root PID)
// ============================================================================
DWORD WINAPI CaptureWorkerThreadProc(void* param) noexcept {
    auto* cap = static_cast<CaptureSession*>(param);

    // 1. Cross-instance single-capture guard mutex (acquired & released on SAME thread)
    wchar_t mutex_name[64]{};
    FormatMirrorMutexName(cap->target_pid, mutex_name);
    HANDLE inst_mutex = CreateMutexW(nullptr, FALSE, mutex_name);
    if (!inst_mutex) {
        cap->init_status = Status::Internal;
        SetEvent(cap->init_done_event);
        return 0u;
    }

    const DWORD lock_wr = WaitForSingleObject(inst_mutex, 0u);
    if (lock_wr != WAIT_OBJECT_0 && lock_wr != WAIT_ABANDONED) {
        CloseHandle(inst_mutex);
        cap->init_status = Status::Busy;
        SetEvent(cap->init_done_event);
        return 0u;
    }

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_init  = SUCCEEDED(com_hr);

    cap->init_status = Status::Ok;
    SetEvent(cap->init_done_event);

    ScopedMmcss mmcss;

    while (WaitForSingleObject(cap->stop_event, 0u) == WAIT_TIMEOUT) {
        ResetEvent(cap->recover_event);

        ProcessLoopbackSession loopback = CreateProcessLoopbackCapture(
            cap->target_pid, cap->include_tree, cap->capture_event, cap->stop_event);

        if (FAILED(loopback.hr) || !loopback.client || !loopback.capture_client) {
            cap->last_capture_hr.store(loopback.hr, std::memory_order_release);
            // Wait for stop or explicit recover signal (no busy spin)
            HANDLE wait_err[2] = {cap->stop_event, cap->recover_event};
            const DWORD wr     = WaitForMultipleObjects(2u, wait_err, FALSE, 2000u);
            if (wr == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        cap->last_capture_hr.store(S_OK, std::memory_order_release);
        const HRESULT start_hr = loopback.client->Start();
        if (FAILED(start_hr)) {
            cap->last_capture_hr.store(start_hr, std::memory_order_release);
            HANDLE wait_err[2] = {cap->stop_event, cap->recover_event};
            if (WaitForMultipleObjects(2u, wait_err, FALSE, 1000u) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        // Real-time hot path: ZERO heap allocations, ZERO blocking locks!
        bool need_recover = false;
        {
            ::sr::audio::detail::ScopedRtHotPath rt_guard;

            while (!need_recover) {
                const bool events = loopback.event_driven && loopback.capture_event;
                HANDLE waits[3] = {cap->stop_event, cap->recover_event, loopback.capture_event};
                const DWORD wr = WaitForMultipleObjects(events ? 3u : 2u, waits, FALSE, events ? INFINITE : 5u);
                if (wr == WAIT_OBJECT_0) break;
                if (wr == WAIT_OBJECT_0 + 1u || wr == WAIT_FAILED) {
                    need_recover = true;
                    break;
                }

                UINT32 next_frames = 0u;
                HRESULT hr         = loopback.capture_client->GetNextPacketSize(&next_frames);
                if (FAILED(hr)) {
                    cap->last_capture_hr.store(hr, std::memory_order_release);
                    need_recover = true;
                    break;
                }

                while (next_frames > 0u) {
                    if (WaitForSingleObject(cap->stop_event, 0u) == WAIT_OBJECT_0) break;
                    BYTE*  data        = nullptr;
                    UINT32 num_frames  = 0u;
                    DWORD  buf_flags   = 0u;
                    UINT64 dev_pos     = 0u;
                    UINT64 qpc_100ns   = 0u;

                    hr = loopback.capture_client->GetBuffer(&data, &num_frames, &buf_flags, &dev_pos, &qpc_100ns);
                    if (hr == AUDCLNT_S_BUFFER_EMPTY) {
                        break;
                    }
                    if (FAILED(hr)) {
                        cap->last_capture_hr.store(hr, std::memory_order_release);
                        need_recover = true;
                        break;
                    }

                    const int64_t qpc_now = QpcNow();
                    const bool is_silent  = ((buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0u) || (data == nullptr);

                    // Split > kMaxPacketFrames bursts into <= 2048-frame pool packets
                    uint32_t offset = 0u;
                    while (offset < num_frames) {
                        const uint32_t chunk = ((num_frames - offset) > kMaxPacketFrames)
                                                   ? kMaxPacketFrames
                                                   : (num_frames - offset);

                        const uint32_t slot = cap->packet_pool.Acquire(1u);
                        if (slot != kInvalidPacketSlot) {
                            RtAudioPacket* pkt = cap->packet_pool.Packet(slot);
                            pkt->frame_count   = chunk;
                            pkt->sample_rate   = loopback.sample_rate_hz;
                            pkt->qpc_timestamp = static_cast<uint64_t>(qpc_now);

                            if (is_silent) {
                                pkt->flags = kPacketFlagSilent;
                                std::memset(pkt->samples, 0, static_cast<size_t>(chunk) * 2u * sizeof(float));
                            } else if (loopback.is_float32) {
                                const auto* fsrc = reinterpret_cast<const float*>(data) + static_cast<size_t>(offset) * 2u;
                                dsp::SanitizeFloat(fsrc, pkt->samples, chunk * 2u);
                                pkt->flags = HasAudibleSignal(pkt->samples, chunk) ? 0u : kPacketFlagSilent;
                            } else {
                                const auto* isrc = reinterpret_cast<const int16_t*>(data) + static_cast<size_t>(offset) * 2u;
                                dsp::Pcm16ToFloat(isrc, pkt->samples, chunk * 2u);
                                pkt->flags = HasAudibleSignal(pkt->samples, chunk) ? 0u : kPacketFlagSilent;
                            }

                            const auto read = cap->fanout.Read();
                            const auto& table = read.Get();

                            RtPacketDesc desc{};
                            desc.slot_index    = slot;
                            desc.frame_count   = chunk;
                            desc.sample_rate   = pkt->sample_rate;
                            desc.flags         = pkt->flags;
                            desc.qpc_timestamp = pkt->qpc_timestamp;

                            for (uint32_t s_i = 0; s_i < table.count; ++s_i) {
                                RenderSink* sink = table.sinks[s_i];
                                if (!sink) continue;
                                const auto state = sink->state.load(std::memory_order_acquire);
                                if (state != SR_MIRROR_STATE_RUNNING && state != SR_MIRROR_STATE_STARTING) {
                                    continue;
                                }
                                // Skip waking sleeping sinks for pure silence packets
                                if ((pkt->flags & kPacketFlagSilent) != 0u &&
                                    sink->consumer_sleeping.load(std::memory_order_acquire)) {
                                    continue;
                                }

                                cap->packet_pool.Retain(slot);
                                const bool was_empty = sink->ring.Empty();
                                if (sink->ring.TryPush(desc)) {
                                    sink->frames_captured.fetch_add(chunk, std::memory_order_relaxed);
                                    if (was_empty || sink->consumer_sleeping.load(std::memory_order_acquire)) {
                                        SetEvent(sink->data_event);
                                    }
                                } else {
                                    cap->packet_pool.Release(slot);
                                    sink->overruns.fetch_add(1u, std::memory_order_relaxed);
                                }
                            }

                            cap->packet_pool.Release(slot);
                        } else {
                            // Pool exhausted: record overrun on active sinks
                            const auto read = cap->fanout.Read();
                            const auto& table = read.Get();
                            for (uint32_t s_i = 0; s_i < table.count; ++s_i) {
                                if (table.sinks[s_i]) {
                                    table.sinks[s_i]->overruns.fetch_add(1u, std::memory_order_relaxed);
                                }
                            }
                        }

                        offset += chunk;
                    }

                    (void)loopback.capture_client->ReleaseBuffer(num_frames);

                    hr = loopback.capture_client->GetNextPacketSize(&next_frames);
                    if (FAILED(hr)) {
                        cap->last_capture_hr.store(hr, std::memory_order_release);
                        need_recover = true;
                        break;
                    }
                }
            }
        }

        (void)loopback.client->Stop();
        loopback.capture_client.Reset();
        loopback.client.Reset();

        if (!need_recover) {
            break;
        }
    }

    if (com_init) {
        CoUninitialize();
    }
    ReleaseMutex(inst_mutex);
    CloseHandle(inst_mutex);
    return 0u;
}

// ============================================================================
// Render Worker Thread (per mirror_id sink)
// ============================================================================
HRESULT OpenRenderDevice(const std::wstring& device_id, RtComPtr<IAudioClient>& out_client) noexcept {
    out_client.Reset();

    RtComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        enumerator.PutVoid());
    if (FAILED(hr) || !enumerator) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    RtComPtr<IMMDevice> device;
    if (device_id.empty()) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.Put());
    } else {
        hr = enumerator->GetDevice(device_id.c_str(), device.Put());
    }
    if (FAILED(hr) || !device) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, out_client.PutVoid());
    return hr;
}

DWORD WINAPI RenderWorkerThreadProc(void* param) noexcept {
    auto* sink = static_cast<RenderSink*>(param);

    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_init  = SUCCEEDED(com_hr);

    ScopedMmcss mmcss;

    uint32_t recovery_attempts = 0u;

    while (WaitForSingleObject(sink->stop_event, 0u) == WAIT_TIMEOUT) {
        ResetEvent(sink->recover_event);
        sink->state.store((recovery_attempts == 0u) ? SR_MIRROR_STATE_STARTING : SR_MIRROR_STATE_RECOVERING,
                          std::memory_order_release);

        RtComPtr<IAudioClient> client;
        HRESULT hr = OpenRenderDevice(sink->device_id, client);
        if (FAILED(hr) || !client) {
            sink->last_hr.store(hr, std::memory_order_release);
            sink->state.store(SR_MIRROR_STATE_FAULTED, std::memory_order_release);
            HANDLE waits[2] = {sink->stop_event, sink->recover_event};
            if (WaitForMultipleObjects(2u, waits, FALSE, 2000u) == WAIT_OBJECT_0) {
                break;
            }
            ++recovery_attempts;
            continue;
        }

        NegotiatedRenderFormat fmt{};
        hr = NegotiateRenderFormat(client.Get(), fmt);
        if (FAILED(hr) || !fmt.wave_format.ptr) {
            sink->last_hr.store(hr, std::memory_order_release);
            sink->state.store(SR_MIRROR_STATE_FAULTED, std::memory_order_release);
            HANDLE waits[2] = {sink->stop_event, sink->recover_event};
            if (WaitForMultipleObjects(2u, waits, FALSE, 2000u) == WAIT_OBJECT_0) {
                break;
            }
            ++recovery_attempts;
            continue;
        }

        const SharedRenderInitResult init_res =
            InitializeSharedRenderClient(client.Get(), sink->device_id, fmt.wave_format.ptr, sink->render_event);
        if (FAILED(init_res.hr) || init_res.buffer_frames == 0u) {
            sink->last_hr.store(init_res.hr, std::memory_order_release);
            sink->state.store(SR_MIRROR_STATE_FAULTED, std::memory_order_release);
            HANDLE waits[2] = {sink->stop_event, sink->recover_event};
            if (WaitForMultipleObjects(2u, waits, FALSE, 2000u) == WAIT_OBJECT_0) {
                break;
            }
            ++recovery_attempts;
            continue;
        }

        RtComPtr<IAudioRenderClient> render_client;
        hr = client->GetService(__uuidof(IAudioRenderClient), render_client.PutVoid());
        if (FAILED(hr) || !render_client) {
            sink->last_hr.store(hr, std::memory_order_release);
            sink->state.store(SR_MIRROR_STATE_FAULTED, std::memory_order_release);
            HANDLE waits[2] = {sink->stop_event, sink->recover_event};
            if (WaitForMultipleObjects(2u, waits, FALSE, 2000u) == WAIT_OBJECT_0) {
                break;
            }
            ++recovery_attempts;
            continue;
        }

        RtComPtr<IAudioClock> audio_clock;
        (void)client->GetService(__uuidof(IAudioClock), audio_clock.PutVoid());

        // Pre-configure resampler, ramp, drift, and clock ONCE on control setup before RT hot loop!
        if (!sink->resampler.Configure(48000u, fmt.sample_rate_hz, 32u)) {
            sink->last_hr.store(E_OUTOFMEMORY, std::memory_order_release);
            sink->state.store(SR_MIRROR_STATE_FAULTED, std::memory_order_release);
            break;
        }

        const RtParamBlock::Snapshot p0 = sink->params.Load();
        sink->ramp.Configure(fmt.sample_rate_hz, p0.EffectiveGain(), 5.0f);
        sink->drift.Reset();
        sink->clock_reader.Reset(AudioClockReader::kDefaultSettleMs);

        if (sink->sync_cluster) {
            sink->sync_cluster->RegisterSink(sink->mirror_id, init_res.latency_ms, fmt.sample_rate_hz);
            sink->params.UpdateLeadFrames(sink->sync_cluster->ComputeLeadFrames(sink->mirror_id));
        }
        sink->latency_ms_bits.store(std::bit_cast<uint32_t>(static_cast<float>(init_res.latency_ms)),
                                    std::memory_order_relaxed);
        sink->last_hr.store(S_OK, std::memory_order_release);
        sink->state.store(SR_MIRROR_STATE_RUNNING, std::memory_order_release);
        recovery_attempts = 0u;

        bool need_recover = false;

        // Outer sleep <-> active RT state machine
        while (!need_recover) {
            // Sleep state (0% idle CPU): wait until stop, recover, or non-silent data arrives
            // Discard any stale wake from active playback, but keep packets that
            // arrived while Stop/Reset was in progress.
            ResetEvent(sink->data_event);
            sink->consumer_sleeping.store(true, std::memory_order_release);
            if (sink->ring.Empty()) {
                HANDLE sleep_waits[3] = {sink->stop_event, sink->recover_event, sink->data_event};
                const DWORD sw        = WaitForMultipleObjects(3u, sleep_waits, FALSE, INFINITE);
                if (sw == WAIT_OBJECT_0) {
                    break;
                }
                if (sw == WAIT_OBJECT_0 + 1u) {
                    need_recover = true;
                    break;
                }
            }

            // Wakeup: prime buffer with silent pre-roll + reset state, then Start()
            sink->resampler.Reset();
            sink->drift.Reset();
            sink->clock_reader.Reset(AudioClockReader::kDefaultSettleMs);
            (void)client->Reset();

            {
                BYTE* pre_buf = nullptr;
                if (SUCCEEDED(render_client->GetBuffer(init_res.buffer_frames, &pre_buf)) && pre_buf) {
                    (void)render_client->ReleaseBuffer(init_res.buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
                }
            }

            hr = client->Start();
            if (FAILED(hr)) {
                sink->last_hr.store(hr, std::memory_order_release);
                need_recover = true;
                break;
            }

            sink->consumer_sleeping.store(false, std::memory_order_release);
            double consecutive_silent_ms = 0.0;
            int64_t last_tick_qpc        = QpcNow();
            bool should_stop_thread      = false;

            // Active RT hot loop: strictly ZERO heap allocation, ZERO blocking locks!
            {
                ::sr::audio::detail::ScopedRtHotPath rt_guard;

                while (!need_recover && !should_stop_thread) {
                    DWORD wr = WAIT_TIMEOUT;
                    if (init_res.used_event_callback && sink->render_event) {
                        HANDLE rt_waits[3] = {sink->stop_event, sink->recover_event, sink->render_event};
                        wr                 = WaitForMultipleObjects(3u, rt_waits, FALSE, 50u);
                    } else {
                        HANDLE rt_waits[2] = {sink->stop_event, sink->recover_event};
                        wr                 = WaitForMultipleObjects(2u, rt_waits, FALSE, 4u);
                    }

                    if (wr == WAIT_OBJECT_0) {
                        should_stop_thread = true;
                        break;
                    }
                    if (wr == WAIT_OBJECT_0 + 1u) {
                        need_recover = true;
                        break;
                    }

                    const int64_t now_qpc = QpcNow();
                    const double dt_ms    = QpcToMs(now_qpc - last_tick_qpc);
                    last_tick_qpc         = now_qpc;
                    const double dt_sec   = (dt_ms > 0.0 && dt_ms < 500.0) ? (dt_ms * 0.001) : 0.005;

                    const RtParamBlock::Snapshot p_snap = sink->params.Load();
                    sink->ramp.SetTarget(p_snap.EffectiveGain());

                    // 1. Consumer-side staleness trim: prevent latency ratchet on stall
                    const uint32_t max_in_frames =
                        static_cast<uint32_t>((kStalenessTrimMs * 48.0) +
                                              static_cast<double>(p_snap.lead_frames));
                    while (sink->ring.ApproxCount() > 4u) {
                        const RtPacketDesc* peek = sink->ring.Peek();
                        if (!peek) {
                            break;
                        }
                        const uint32_t approx_frames =
                            sink->resampler.AvailableInputFrames() + (sink->ring.ApproxCount() * peek->frame_count);
                        if (approx_frames <= max_in_frames) {
                            break;
                        }
                        RtPacketDesc dropped{};
                        if (sink->ring.TryPop(dropped)) {
                            sink->capture->packet_pool.Release(dropped.slot_index);
                            sink->overruns.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }

                    // 2. Pop packets from SPSC ring into StereoResampler, releasing pool slots immediately
                    bool saw_audio_packet = false;
                    RtPacketDesc desc{};
                    while (sink->resampler.AvailableInputFrames() + kMaxPacketFrames <= dsp::StereoResampler::kHistoryCap) {
                        if (!sink->ring.TryPop(desc)) {
                            break;
                        }
                        const RtAudioPacket* pkt = sink->capture->packet_pool.Packet(desc.slot_index);
                        if (pkt && desc.frame_count > 0u) {
                            (void)sink->resampler.PushInputFrames(pkt->samples, desc.frame_count);
                            if ((desc.flags & kPacketFlagSilent) == 0u) {
                                saw_audio_packet = true;
                            }
                        }
                        sink->capture->packet_pool.Release(desc.slot_index);
                    }

                    // 3. Query WASAPI render padding & drift controller
                    UINT32 padding = 0u;
                    hr             = client->GetCurrentPadding(&padding);
                    if (FAILED(hr)) {
                        sink->last_hr.store(hr, std::memory_order_release);
                        need_recover = true;
                        break;
                    }

                    const uint32_t avail = (padding < init_res.buffer_frames) ? (init_res.buffer_frames - padding) : 0u;
                    if (avail == 0u) {
                        continue;
                    }

                    if (audio_clock) {
                        double dev_ms  = 0.0;
                        double wall_ms = 0.0;
                        (void)sink->clock_reader.UpdateFromClock(audio_clock.Get(), dev_ms, wall_ms);
                    }

                    const double lead_ms     = (static_cast<double>(p_snap.lead_frames) * 1000.0) /
                                               static_cast<double>(fmt.sample_rate_hz);
                    const double target_ms   = kBaseTargetFillMs + lead_ms;
                    const double measured_ms = (static_cast<double>(sink->resampler.AvailableInputFrames()) / 48.0) +
                                               ((static_cast<double>(padding) * 1000.0) /
                                                static_cast<double>(fmt.sample_rate_hz));

                    const double drift_ratio = sink->drift.Update(measured_ms, target_ms, dt_sec);
                    sink->drift_ratio_bits.store(std::bit_cast<uint32_t>(static_cast<float>(drift_ratio)),
                                                 std::memory_order_relaxed);
                    sink->latency_ms_bits.store(
                        std::bit_cast<uint32_t>(static_cast<float>(init_res.latency_ms + measured_ms)),
                        std::memory_order_relaxed);

                    const uint32_t write_cap = (avail > kMaxPacketFrames) ? kMaxPacketFrames : avail;
                    const uint32_t produced  = sink->resampler.ReadOutputFrames(
                        sink->scratch->resampled, write_cap, drift_ratio);

                    BYTE* render_buf = nullptr;
                    hr               = render_client->GetBuffer(write_cap, &render_buf);
                    if (FAILED(hr) || !render_buf) {
                        sink->last_hr.store(hr, std::memory_order_release);
                        need_recover = true;
                        break;
                    }

                    bool block_audible = saw_audio_packet;
                    if (produced == 0u) {
                        // Underrun / silence
                        // A drained FIR still holds up to taps-1 input frames. With
                        // no new packets these cannot produce any more output.
                        if (!saw_audio_packet) {
                            consecutive_silent_ms += (static_cast<double>(write_cap) * 1000.0) /
                                                     static_cast<double>(fmt.sample_rate_hz);
                        } else {
                            consecutive_silent_ms = 0.0;
                            sink->underruns.fetch_add(1u, std::memory_order_relaxed);
                        }
                        hr = render_client->ReleaseBuffer(write_cap, AUDCLNT_BUFFERFLAGS_SILENT);
                    } else {
                        if (produced < write_cap) {
                            std::memset(sink->scratch->resampled + static_cast<size_t>(produced) * 2u,
                                        0,
                                        static_cast<size_t>(write_cap - produced) * 2u * sizeof(float));
                            sink->underruns.fetch_add(1u, std::memory_order_relaxed);
                        }

                        sink->ramp.ApplyToStereo(sink->scratch->resampled, sink->scratch->gained, write_cap);
                        if (!block_audible) {
                            block_audible = HasAudibleSignal(sink->scratch->gained, write_cap);
                        }

                        if (!block_audible) {
                            consecutive_silent_ms += (static_cast<double>(write_cap) * 1000.0) /
                                                     static_cast<double>(fmt.sample_rate_hz);
                            hr = render_client->ReleaseBuffer(write_cap, AUDCLNT_BUFFERFLAGS_SILENT);
                        } else {
                            consecutive_silent_ms = 0.0;

                            if (fmt.is_float32 && fmt.channels == 2u) {
                                std::memcpy(render_buf,
                                            sink->scratch->gained,
                                            static_cast<size_t>(write_cap) * 2u * sizeof(float));
                            } else if (fmt.is_pcm16 && fmt.channels == 2u) {
                                dsp::FloatToPcm16(sink->scratch->gained,
                                                  reinterpret_cast<int16_t*>(render_buf),
                                                  write_cap * 2u);
                            } else if (fmt.is_float32 && fmt.channels > 2u) {
                                dsp::StereoToSurround(sink->scratch->gained,
                                                      reinterpret_cast<float*>(render_buf),
                                                      write_cap,
                                                      fmt.channels);
                            }
                            hr = render_client->ReleaseBuffer(write_cap, 0u);
                        }

                        sink->frames_rendered.fetch_add(produced, std::memory_order_relaxed);
                    }

                    if (FAILED(hr)) {
                        sink->last_hr.store(hr, std::memory_order_release);
                        need_recover = true;
                        break;
                    }

                    // 4. 500 ms digital silence auto-stop to sleep!
                    if (consecutive_silent_ms >= kSilenceAutoStopMs) {
                        break;
                    }
                }
            } // exit ScopedRtHotPath

            (void)client->Stop();
            (void)client->Reset();

            if (should_stop_thread) {
                break;
            }
            if (need_recover) {
                InvalidateEndpointProbeCache(sink->device_id);
            }
        }

        sink->state.store(SR_MIRROR_STATE_RECOVERING, std::memory_order_release);
        DrainSinkRingToPool(sink);
        if (sink->sync_cluster) {
            sink->sync_cluster->UnregisterSink(sink->mirror_id);
        }

        audio_clock.Reset();
        render_client.Reset();
        client.Reset();

        if (!need_recover) {
            break;
        }
        ++recovery_attempts;
    }

    sink->consumer_sleeping.store(true, std::memory_order_release);
    DrainSinkRingToPool(sink);
    sink->state.store(SR_MIRROR_STATE_STOPPED, std::memory_order_release);

    if (com_init) {
        CoUninitialize();
    }
    return 0u;
}

} // namespace

// ============================================================================
// MirrorEngine::Impl & Public Facade
// ============================================================================
struct MirrorEngine::Impl {
    mutable SRWLOCK              lock      = SRWLOCK_INIT;
    SRWLOCK                      stop_lock = SRWLOCK_INIT;
    MirrorSyncCluster            sync_cluster;
    std::atomic<uint64_t>        next_mirror_id{1u};
    std::atomic<uint32_t>        active_count{0u};
    std::vector<CaptureSession*> captures;

    explicit Impl(uint32_t sync_cluster_ms) noexcept
        : sync_cluster(sync_cluster_ms) {}

    ~Impl() noexcept {
        StopAll();
    }

    void StopAll() noexcept {
        AcquireSRWLockExclusive(&stop_lock);
        std::vector<CaptureSession*> to_destroy;
        AcquireSRWLockExclusive(&lock);
        to_destroy.swap(captures);
        active_count.store(0u, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock);

        for (CaptureSession* cap : to_destroy) {
            ShutdownCaptureSession(cap);
        }
        ReleaseSRWLockExclusive(&stop_lock);
    }

    void ShutdownCaptureSession(CaptureSession* cap) noexcept {
        if (!cap) {
            return;
        }
        // Signal every worker before joining. Workers own raw references to the
        // session, pool and sinks until thread exit, even during COM teardown.
        if (cap->stop_event) {
            SetEvent(cap->stop_event);
        }
        for (RenderSink* s : cap->owned_sinks) {
            if (s && s->stop_event) SetEvent(s->stop_event);
        }
        if (cap->thread) {
            WaitForSingleObject(cap->thread, INFINITE);
        }

        // Stop & join all render sinks
        for (RenderSink* s : cap->owned_sinks) {
            if (!s) continue;
            if (s->thread) {
                WaitForSingleObject(s->thread, INFINITE);
            }
            DrainSinkRingToPool(s);
            sync_cluster.UnregisterSink(s->mirror_id);
            delete s;
        }
        cap->owned_sinks.clear();
        cap->packet_pool.Shutdown();
        delete cap;
    }
};

MirrorEngine::MirrorEngine(uint32_t sync_cluster_ms) noexcept
    : impl_(new (std::nothrow) Impl(sync_cluster_ms)) {}

MirrorEngine::~MirrorEngine() noexcept {
    delete impl_;
    impl_ = nullptr;
}

Status MirrorEngine::StartMirror(const MirrorSpec& spec, uint64_t& out_mirror_id) noexcept {
    out_mirror_id = 0u;
    if (!impl_) {
        return Status::Internal;
    }
    if (spec.target_pid == 0u) {
        return Status::InvalidArg;
    }
    if (!IsProcessLoopbackSupported()) {
        return Status::NotSupported;
    }

    const uint64_t ep_hash = HashWideInsensitive(spec.target_device_id.c_str());

    AcquireSRWLockExclusive(&impl_->lock);

    CaptureSession* existing_cap = nullptr;
    for (CaptureSession* cap : impl_->captures) {
        if (cap && cap->target_pid == spec.target_pid && cap->include_tree == spec.include_tree) {
            existing_cap = cap;
            break;
        }
    }

    if (existing_cap) {
        if (existing_cap->owned_sinks.size() >= kMaxSinksPerCapture) {
            ReleaseSRWLockExclusive(&impl_->lock);
            return Status::QueueFull;
        }
        // MirrorAliasPolicy: disallow duplicate physical render endpoint on same capture
        for (const RenderSink* s : existing_cap->owned_sinks) {
            if (s && s->endpoint_hash == ep_hash) {
                ReleaseSRWLockExclusive(&impl_->lock);
                return Status::Busy;
            }
        }
    }

    // Create CaptureSession on demand if this is the first mirror for (pid, include_tree)
    CaptureSession* new_cap = nullptr;
    if (!existing_cap) {
        new_cap = new (std::nothrow) CaptureSession();
        if (!new_cap) {
            ReleaseSRWLockExclusive(&impl_->lock);
            return Status::Internal;
        }
        new_cap->target_pid   = spec.target_pid;
        new_cap->include_tree = spec.include_tree;

        if (!new_cap->packet_pool.Initialize()) {
            delete new_cap;
            ReleaseSRWLockExclusive(&impl_->lock);
            return Status::Internal;
        }

        new_cap->stop_event      = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        new_cap->capture_event   = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        new_cap->recover_event   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        new_cap->init_done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!new_cap->stop_event || !new_cap->capture_event ||
            !new_cap->recover_event || !new_cap->init_done_event) {
            delete new_cap;
            ReleaseSRWLockExclusive(&impl_->lock);
            return Status::Internal;
        }

        new_cap->thread = CreateThread(nullptr, 0u, CaptureWorkerThreadProc, new_cap, 0u, nullptr);
        if (!new_cap->thread) {
            delete new_cap;
            ReleaseSRWLockExclusive(&impl_->lock);
            return Status::Internal;
        }

        // Wait briefly for cross-instance mutex check on capture thread (non-blocking w.r.t. COM activation)
        const DWORD init_wait = WaitForSingleObject(new_cap->init_done_event, 3000u);
        if (init_wait != WAIT_OBJECT_0 || new_cap->init_status != Status::Ok) {
            const Status st = init_wait == WAIT_OBJECT_0 ? new_cap->init_status : Status::Internal;
            ReleaseSRWLockExclusive(&impl_->lock);
            impl_->ShutdownCaptureSession(new_cap);
            return st;
        }

        impl_->captures.push_back(new_cap);
        existing_cap = new_cap;
    }

    // Create RenderSink and pre-allocate aligned scratch buffers ONCE on control thread
    auto* sink = new (std::nothrow) RenderSink();
    if (!sink) {
        if (new_cap) {
            impl_->captures.pop_back();
            ReleaseSRWLockExclusive(&impl_->lock);
            impl_->ShutdownCaptureSession(new_cap);
            return Status::Internal;
        }
        ReleaseSRWLockExclusive(&impl_->lock);
        return Status::Internal;
    }

    void* scratch_raw = _aligned_malloc(sizeof(RenderScratchBuffers), 64u);
    if (!scratch_raw) {
        delete sink;
        if (new_cap) {
            impl_->captures.pop_back();
            ReleaseSRWLockExclusive(&impl_->lock);
            impl_->ShutdownCaptureSession(new_cap);
            return Status::Internal;
        }
        ReleaseSRWLockExclusive(&impl_->lock);
        return Status::Internal;
    }
    sink->scratch = ::new (scratch_raw) RenderScratchBuffers();

    const uint64_t id   = impl_->next_mirror_id.fetch_add(1u, std::memory_order_relaxed);
    sink->mirror_id     = id;
    sink->endpoint_hash = ep_hash;
    sink->device_id     = spec.target_device_id;
    sink->capture       = existing_cap;
    sink->sync_cluster  = &impl_->sync_cluster;
    sink->params.Store(spec.gain, spec.muted, 0u);

    sink->stop_event    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sink->data_event    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    sink->render_event  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    sink->recover_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!sink->stop_event || !sink->data_event || !sink->render_event || !sink->recover_event) {
        delete sink;
        if (new_cap) {
            impl_->captures.pop_back();
            ReleaseSRWLockExclusive(&impl_->lock);
            impl_->ShutdownCaptureSession(new_cap);
            return Status::Internal;
        }
        ReleaseSRWLockExclusive(&impl_->lock);
        return Status::Internal;
    }

    sink->thread = CreateThread(nullptr, 0u, RenderWorkerThreadProc, sink, 0u, nullptr);
    if (!sink->thread) {
        delete sink;
        if (new_cap) {
            impl_->captures.pop_back();
            ReleaseSRWLockExclusive(&impl_->lock);
            impl_->ShutdownCaptureSession(new_cap);
            return Status::Internal;
        }
        ReleaseSRWLockExclusive(&impl_->lock);
        return Status::Internal;
    }

    existing_cap->owned_sinks.push_back(sink);
    PublishFanoutTable(existing_cap);
    UpdateClusterLeadFramesLocked(existing_cap, &impl_->sync_cluster);
    impl_->active_count.fetch_add(1u, std::memory_order_release);

    ReleaseSRWLockExclusive(&impl_->lock);

    out_mirror_id = id;
    return Status::Ok;
}

Status MirrorEngine::UpdateMirrorGain(uint64_t mirror_id, float gain, bool muted) noexcept {
    if (!impl_ || mirror_id == 0u) {
        return Status::InvalidArg;
    }

    AcquireSRWLockShared(&impl_->lock);
    for (CaptureSession* cap : impl_->captures) {
        if (!cap) continue;
        for (RenderSink* s : cap->owned_sinks) {
            if (s && s->mirror_id == mirror_id) {
                s->params.UpdateGainMute(gain, muted);
                ReleaseSRWLockShared(&impl_->lock);
                return Status::Ok;
            }
        }
    }
    ReleaseSRWLockShared(&impl_->lock);
    return Status::DeviceNotFound;
}

Status MirrorEngine::GetMirrorStats(uint64_t mirror_id, MirrorStats& out_stats) const noexcept {
    out_stats = MirrorStats{};
    if (!impl_ || mirror_id == 0u) {
        return Status::InvalidArg;
    }

    AcquireSRWLockShared(&impl_->lock);
    for (const CaptureSession* cap : impl_->captures) {
        if (!cap) continue;
        for (const RenderSink* s : cap->owned_sinks) {
            if (s && s->mirror_id == mirror_id) {
                out_stats.frames_captured      = s->frames_captured.load(std::memory_order_relaxed);
                out_stats.frames_rendered      = s->frames_rendered.load(std::memory_order_relaxed);
                out_stats.underruns            = s->underruns.load(std::memory_order_relaxed);
                out_stats.overruns             = s->overruns.load(std::memory_order_relaxed);
                out_stats.drift_ratio          = std::bit_cast<float>(s->drift_ratio_bits.load(std::memory_order_relaxed));
                out_stats.estimated_latency_ms = std::bit_cast<float>(s->latency_ms_bits.load(std::memory_order_relaxed));
                const int32_t sink_hr          = s->last_hr.load(std::memory_order_acquire);
                const int32_t cap_hr           = cap->last_capture_hr.load(std::memory_order_acquire);
                out_stats.last_hr              = FAILED(sink_hr) ? sink_hr : cap_hr;
                out_stats.state                = s->state.load(std::memory_order_acquire);
                ReleaseSRWLockShared(&impl_->lock);
                return Status::Ok;
            }
        }
    }
    ReleaseSRWLockShared(&impl_->lock);
    return Status::DeviceNotFound;
}

void MirrorEngine::StopMirror(uint64_t mirror_id) noexcept {
    if (!impl_ || mirror_id == 0u) {
        return;
    }

    AcquireSRWLockExclusive(&impl_->stop_lock);

    RenderSink*     retired_sink = nullptr;
    CaptureSession* retired_cap  = nullptr;

    AcquireSRWLockExclusive(&impl_->lock);
    for (size_t c = 0; c < impl_->captures.size(); ++c) {
        CaptureSession* cap = impl_->captures[c];
        if (!cap) continue;
        for (size_t i = 0; i < cap->owned_sinks.size(); ++i) {
            if (cap->owned_sinks[i] && cap->owned_sinks[i]->mirror_id == mirror_id) {
                retired_sink = cap->owned_sinks[i];
                cap->owned_sinks.erase(cap->owned_sinks.begin() + static_cast<ptrdiff_t>(i));
                PublishFanoutTable(cap);
                impl_->active_count.fetch_sub(1u, std::memory_order_release);

                if (cap->owned_sinks.empty()) {
                    retired_cap = cap;
                    impl_->captures.erase(impl_->captures.begin() + static_cast<ptrdiff_t>(c));
                } else {
                    UpdateClusterLeadFramesLocked(cap, &impl_->sync_cluster);
                }
                break;
            }
        }
        if (retired_sink) {
            break;
        }
    }
    ReleaseSRWLockExclusive(&impl_->lock);

    if (!retired_sink) {
        ReleaseSRWLockExclusive(&impl_->stop_lock);
        return;
    }

    if (retired_cap) {
        // Re-attach temporarily to retired_cap so ShutdownCaptureSession drains & joins cleanly
        retired_cap->owned_sinks.push_back(retired_sink);
        impl_->ShutdownCaptureSession(retired_cap);
        ReleaseSRWLockExclusive(&impl_->stop_lock);
        return;
    }

    // Publication has already waited for any reader of the retired table.
    if (retired_sink->stop_event) SetEvent(retired_sink->stop_event);
    if (retired_sink->thread) {
        WaitForSingleObject(retired_sink->thread, INFINITE);
    }
    DrainSinkRingToPool(retired_sink);
    impl_->sync_cluster.UnregisterSink(retired_sink->mirror_id);
    delete retired_sink;

    ReleaseSRWLockExclusive(&impl_->stop_lock);
}

void MirrorEngine::StopAll() noexcept {
    if (impl_) {
        impl_->StopAll();
    }
}

uint32_t MirrorEngine::ActiveMirrorCount() const noexcept {
    return impl_ ? impl_->active_count.load(std::memory_order_acquire) : 0u;
}

void MirrorEngine::SetSyncClusterSpreadMs(uint32_t spread_ms) noexcept {
    if (!impl_) {
        return;
    }
    impl_->sync_cluster.SetSpreadMs(spread_ms);
    AcquireSRWLockShared(&impl_->lock);
    for (CaptureSession* cap : impl_->captures) {
        UpdateClusterLeadFramesLocked(cap, &impl_->sync_cluster);
    }
    ReleaseSRWLockShared(&impl_->lock);
}

void MirrorEngine::NotifyPowerResume() noexcept {
    ClearAllEndpointProbeCache();
    if (!impl_) {
        return;
    }
    AcquireSRWLockShared(&impl_->lock);
    for (CaptureSession* cap : impl_->captures) {
        if (!cap) continue;
        if (cap->recover_event) SetEvent(cap->recover_event);
        for (RenderSink* s : cap->owned_sinks) {
            if (s && s->recover_event) {
                SetEvent(s->recover_event);
            }
        }
    }
    ReleaseSRWLockShared(&impl_->lock);
}

void MirrorEngine::InvalidateEndpointProbeCache(std::wstring_view endpoint_id) noexcept {
    ::sr::audio::rt::InvalidateEndpointProbeCache(endpoint_id);
}

bool MirrorEngine::IsProcessLoopbackSupported() noexcept {
    return IsProcessLoopbackOsSupported();
}

} // namespace sr::audio::rt

#endif
