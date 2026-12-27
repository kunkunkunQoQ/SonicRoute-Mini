#include "mirror_engine.hpp"

#if !defined(SR_AUDIO_ENABLE_RT_MIRROR) || (SR_AUDIO_ENABLE_RT_MIRROR == 0)

namespace sr::audio::rt {

struct MirrorEngine::Impl {};

MirrorEngine::MirrorEngine(uint32_t, MirrorStreamFactory) noexcept {}
MirrorEngine::~MirrorEngine() noexcept = default;

Status MirrorEngine::StartMirror(const MirrorSpec&, uint64_t& out_mirror_id, const AudioSnapshot*) noexcept {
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
void MirrorEngine::ReconcileEndpoints(const AudioSnapshot&, const std::vector<std::wstring>&) noexcept {}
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
#include "../internal/com_runtime.hpp"

#include <algorithm>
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

#if defined(_M_X64) || defined(_M_IX86)
#include <xmmintrin.h>
#elif defined(_M_ARM64)
#include <intrin.h>
#endif

namespace sr::audio::rt {

namespace {

// RAII Flush-To-Zero / Denormals-Are-Zero guard for RT audio worker threads.
// Prevents x86/ARM64 denormal microcode stalls when decaying audio tails enter the 32-tap FIR.
class ScopedFtzDaz {
public:
    ScopedFtzDaz() noexcept {
#if defined(_M_X64) || defined(_M_IX86)
        saved_csr_ = _mm_getcsr();
        // Bit 15 = FTZ (0x8000), Bit 6 = DAZ (0x0040)
        _mm_setcsr(saved_csr_ | 0x8040u);
#elif defined(_M_ARM64)
        saved_fpcr_ = _ReadStatusReg(ARM64_FPCR);
        _WriteStatusReg(ARM64_FPCR, saved_fpcr_ | (1ULL << 24));
#endif
    }
    ~ScopedFtzDaz() noexcept {
#if defined(_M_X64) || defined(_M_IX86)
        _mm_setcsr(saved_csr_);
#elif defined(_M_ARM64)
        _WriteStatusReg(ARM64_FPCR, saved_fpcr_);
#endif
    }
    ScopedFtzDaz(const ScopedFtzDaz&) = delete;
    ScopedFtzDaz& operator=(const ScopedFtzDaz&) = delete;

private:
#if defined(_M_X64) || defined(_M_IX86)
    unsigned int saved_csr_ = 0u;
#elif defined(_M_ARM64)
    uint64_t saved_fpcr_ = 0u;
#endif
};

HANDLE CreateHighResPollTimer() noexcept {
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    HANDLE h = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (h != nullptr) {
        return h;
    }
#endif
    return CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

void ArmHighResPollTimer(HANDLE timer, uint32_t delay_ms) noexcept {
    if (!timer) return;
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(delay_ms) * 10000LL;
    (void)SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
}

bool AppMatchesPidOrSibling(const AppAudioInfo& app, uint32_t pid) noexcept {
    if (app.pid == pid) return true;
    for (uint32_t sib : app.sibling_pids) {
        if (sib == pid) return true;
    }
    return false;
}

bool SourceAppPlayingOnEndpoint(
    const AudioSnapshot& snapshot,
    uint32_t             target_pid,
    std::wstring_view    endpoint_id) noexcept
{
    for (const auto& app : snapshot.apps) {
        if (app.is_system_sounds) continue;
        if (!AppMatchesPidOrSibling(app, target_pid)) continue;
        for (const auto& active_id : app.active_render_ids) {
            if (detail::WideEqualsInsensitive(active_id, endpoint_id)) {
                return true;
            }
        }
    }
    return false;
}

inline constexpr double   kSilenceAutoStopMs   = 500.0;
inline constexpr double   kStalenessTrimMs     = 120.0;
// One 10 ms capture quantum plus scheduling and FIR headroom, *after*
// servicing the current render request. WASAPI padding is not readable input.
inline constexpr double   kTargetInputMs       = 14.0;

struct alignas(64) RenderScratchBuffers {
    alignas(32) float   resampled[kMaxPacketFrames * 2u]{};
    alignas(32) float   gained[kMaxPacketFrames * 2u]{};
};

struct CaptureSession;

struct RenderSink {
    uint64_t        mirror_id     = 0u;
    uint64_t        endpoint_hash = 0u;
    std::wstring    device_id;
    std::wstring    resolved_id; // Topology/control thread only.
    bool            avoid_native_output = false;
    CaptureSession* capture       = nullptr;

    SinkPacketRing                  ring;
    RtParamBlock                    params;
    dsp::StereoResampler            resampler;
    DezipperRamp                    ramp;
    AudioDriftController            drift;
    RenderScratchBuffers*           scratch = nullptr;

    HANDLE stop_event    = nullptr;
    HANDLE data_event    = nullptr;
    HANDLE render_event  = nullptr;
    HANDLE recover_event = nullptr;
    HANDLE thread        = nullptr;

    // Separate atomics onto distinct 64-byte cache lines by writer thread to eliminate
    // cross-core MESI false sharing between capture, render, and control threads.
    // Control / sleep-handshake cache line:
    alignas(64) std::atomic<bool>     consumer_sleeping{true};
    // S_OK opens the client, S_FALSE parks an alias, an error parks a missing endpoint.
    std::atomic<HRESULT>              hold_hr{S_OK};
    std::atomic<int32_t>              last_hr{S_OK};
    std::atomic<uint32_t>             state{SR_MIRROR_STATE_STARTING};

    // Capture-thread-written stats cache line:
    alignas(64) std::atomic<uint64_t> frames_captured{0u};
    std::atomic<uint32_t>             overruns{0u};

    // Render-thread-written stats cache line:
    alignas(64) std::atomic<uint64_t> frames_rendered{0u};
    std::atomic<uint32_t>             underruns{0u};
    std::atomic<uint32_t>             drift_ratio_bits{std::bit_cast<uint32_t>(1.0f)};
    std::atomic<uint32_t>             latency_ms_bits{std::bit_cast<uint32_t>(0.0f)};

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
    MirrorStreamFactory streams;
    uint32_t target_pid   = 0u;
    bool     include_tree = true;

    RtPacketPool packet_pool;
    MirrorSyncCluster sync_cluster;

    CaptureFanout<SinkFanoutTable> fanout;
    std::atomic<int32_t>  last_capture_hr{S_OK};
    std::atomic<bool>     has_demand{true};
    std::atomic<bool>     stop_requested{false};
    std::atomic<bool>     recover_requested{false};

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

void UpdateCaptureDemand(CaptureSession* cap) noexcept {
    const bool demand = std::any_of(cap->owned_sinks.begin(), cap->owned_sinks.end(),
        [](const RenderSink* sink) { return sink->hold_hr.load() == S_OK; });
    if (cap->has_demand.exchange(demand) != demand) {
        cap->recover_requested.store(true, std::memory_order_release);
        SetEvent(cap->recover_event);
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
    if (tbl.count) UpdateCaptureDemand(cap);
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

    ScopedMmcss  mmcss;
    ScopedFtzDaz ftz_daz;
    HANDLE       poll_timer = nullptr;

    while (!cap->stop_requested.load(std::memory_order_acquire) &&
           WaitForSingleObject(cap->stop_event, 0u) == WAIT_TIMEOUT) {
        cap->recover_requested.store(false, std::memory_order_release);
        ResetEvent(cap->recover_event);
        if (!cap->has_demand.load()) {
            HANDLE waits[] = {cap->stop_event, cap->recover_event};
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1u) break;
            continue;
        }

        ProcessLoopbackSession loopback = cap->streams.capture(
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

        const bool events = loopback.event_driven && loopback.capture_event;
        if (!events && !poll_timer) {
            // Create high-res waitable timer lazily ONLY in polling fallback mode so a 5 ms
            // wait doesn't stretch to 15.6 ms under default Windows timer resolution.
            poll_timer = CreateHighResPollTimer();
        }

        // Real-time hot path: ZERO heap allocations, ZERO blocking locks!
        bool need_recover = false;
        {
            ::sr::audio::detail::ScopedRtHotPath rt_guard;

            while (!need_recover) {
                DWORD wr = WAIT_TIMEOUT;
                if (events) {
                    HANDLE waits[3] = {cap->stop_event, cap->recover_event, loopback.capture_event};
                    wr = WaitForMultipleObjects(3u, waits, FALSE, INFINITE);
                } else if (poll_timer) {
                    ArmHighResPollTimer(poll_timer, 5u);
                    HANDLE waits[3] = {cap->stop_event, cap->recover_event, poll_timer};
                    wr = WaitForMultipleObjects(3u, waits, FALSE, INFINITE);
                } else {
                    HANDLE waits[2] = {cap->stop_event, cap->recover_event};
                    wr = WaitForMultipleObjects(2u, waits, FALSE, 5u);
                }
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
                    if (cap->stop_requested.load(std::memory_order_relaxed)) break;
                    if (cap->recover_requested.load(std::memory_order_relaxed)) {
                        need_recover = true;
                        break;
                    }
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

                            const bool in_reserve = cap->packet_pool.FreeCount() < kPacketReserve;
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

                                if (sink->ring.Enqueue(cap->packet_pool, desc, in_reserve)) {
                                    sink->frames_captured.fetch_add(chunk, std::memory_order_relaxed);
                                    // Active sinks wait on WASAPI, not data_event. Pair
                                    // this exchange with the sleep-side recheck below.
                                    if (!(pkt->flags & kPacketFlagSilent) && sink->consumer_sleeping.exchange(false)) {
                                        SetEvent(sink->data_event);
                                    }
                                } else {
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

                    hr = loopback.capture_client->ReleaseBuffer(num_frames);
                    if (FAILED(hr)) {
                        cap->last_capture_hr.store(hr, std::memory_order_release);
                        need_recover = true;
                        break;
                    }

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
        // A client can start successfully but fail every read. Do not spin on
        // repeated activations. Explicit topology/resume events bypass this wait.
        HANDLE retry[] = {cap->stop_event, cap->recover_event};
        if (WaitForMultipleObjects(2, retry, FALSE, 250u) == WAIT_OBJECT_0) break;
    }

    if (poll_timer) {
        CloseHandle(poll_timer);
        poll_timer = nullptr;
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

    ScopedMmcss  mmcss;
    ScopedFtzDaz ftz_daz;
    HANDLE       poll_timer = nullptr;

    DWORD retry_ms = 0;
    HANDLE waits[] = {sink->stop_event, sink->recover_event};
    while (WaitForSingleObject(sink->stop_event, 0u) == WAIT_TIMEOUT) {
        if (retry_ms) {
            sink->state.store(SR_MIRROR_STATE_FAULTED, std::memory_order_release);
            DrainSinkRingToPool(sink);
            const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, retry_ms);
            if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) break;
            if (wr == WAIT_OBJECT_0 + 1u) retry_ms = 0;
        }
        ResetEvent(sink->recover_event);
        const HRESULT hold = sink->hold_hr.load();
        if (hold != S_OK) {
            sink->last_hr.store(hold, std::memory_order_release);
            sink->state.store(FAILED(hold) ? SR_MIRROR_STATE_FAULTED : SR_MIRROR_STATE_RECOVERING,
                              std::memory_order_release);
            DrainSinkRingToPool(sink);
            // Known offline or already playing natively. Only topology or stop
            // can change this condition. Release all client resources while parked.
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1u) break;
            retry_ms = 0;
            continue;
        }

        sink->state.store(SR_MIRROR_STATE_RECOVERING, std::memory_order_release);
        const auto fail = [&](HRESULT error) {
            sink->last_hr.store(FAILED(error) ? error : E_FAIL, std::memory_order_release);
            retry_ms = retry_ms ? (std::min)(retry_ms * 2u, DWORD{4000}) : 125u;
        };
        RtComPtr<IAudioClient> client;
        HRESULT hr = sink->capture->streams.render(sink->device_id, client);
        if (FAILED(hr) || !client) {
            fail(hr);
            continue;
        }

        NegotiatedRenderFormat fmt{};
        hr = NegotiateRenderFormat(client.Get(), fmt);
        if (FAILED(hr) || !fmt.wave_format.ptr) {
            fail(hr);
            continue;
        }

        auto init_res = InitializeSharedRenderClient(
            client.Get(), sink->device_id, fmt.wave_format.ptr, sink->render_event);
        if ((init_res.retry_without_event || init_res.retry_default_period) &&
            WaitForMultipleObjects(2, waits, FALSE, 0) == WAIT_TIMEOUT) {
            // Either SetEventHandle failed or VerifyShortPeriodLoopback rejected the short period
            // after Initialize had already consumed this client. Re-open a fresh client and
            // renegotiate (ProbeVerdict::Failed is now cached when retry_default_period is set).
            const HANDLE retry_ev = init_res.retry_without_event ? nullptr : sink->render_event;
            client.Reset();
            hr = sink->capture->streams.render(sink->device_id, client);
            if (SUCCEEDED(hr)) hr = NegotiateRenderFormat(client.Get(), fmt);
            if (FAILED(hr)) {
                fail(hr);
                continue;
            }
            init_res = InitializeSharedRenderClient(client.Get(), sink->device_id, fmt.wave_format.ptr, retry_ev);
            if (init_res.retry_without_event && retry_ev != nullptr &&
                WaitForMultipleObjects(2, waits, FALSE, 0) == WAIT_TIMEOUT) {
                client.Reset();
                hr = sink->capture->streams.render(sink->device_id, client);
                if (SUCCEEDED(hr)) hr = NegotiateRenderFormat(client.Get(), fmt);
                if (FAILED(hr)) {
                    fail(hr);
                    continue;
                }
                init_res = InitializeSharedRenderClient(client.Get(), sink->device_id, fmt.wave_format.ptr, nullptr);
            }
        }
        if (FAILED(init_res.hr) || init_res.buffer_frames == 0u) {
            fail(init_res.hr);
            continue;
        }

        RtComPtr<IAudioRenderClient> render_client;
        hr = client->GetService(__uuidof(IAudioRenderClient), render_client.PutVoid());
        if (FAILED(hr) || !render_client) {
            fail(hr);
            continue;
        }

        if (!sink->resampler.Configure(48000u, fmt.sample_rate_hz, 32u)) {
            fail(E_OUTOFMEMORY);
            continue;
        }
        if (WaitForSingleObject(sink->recover_event, 0u) == WAIT_OBJECT_0) {
            retry_ms = 0;
            continue;
        }

        const RtParamBlock::Snapshot p0 = sink->params.Load();
        sink->ramp.Configure(fmt.sample_rate_hz, p0.EffectiveGain(), 5.0f);
        sink->drift.Reset();
        sink->capture->sync_cluster.RegisterSink(sink->mirror_id, init_res.latency_ms,
                                                  fmt.sample_rate_hz, &sink->params);
        sink->latency_ms_bits.store(std::bit_cast<uint32_t>(static_cast<float>(init_res.latency_ms)),
                                    std::memory_order_relaxed);
        sink->last_hr.store(S_OK, std::memory_order_release);
        sink->state.store(SR_MIRROR_STATE_RUNNING, std::memory_order_release);

        bool need_recover = false;

        // Outer sleep <-> active RT state machine
        while (!need_recover) {
            // Sleep state (0% idle CPU): wait until stop, recover, or non-silent data arrives
            // Discard any stale wake from active playback, but keep packets that
            // arrived while Stop/Reset was in progress.
            ResetEvent(sink->data_event);
            sink->consumer_sleeping.exchange(true);
            // Silence queued during Stop must not start another half-second
            // render cycle. Preserve the first real packet across the boundary.
            while (const auto* head = sink->ring.Peek()) {
                if (!(head->flags & kPacketFlagSilent)) break;
                RtPacketDesc silent{};
                if (!sink->ring.TryPop(silent)) break;
                sink->capture->packet_pool.Release(silent.slot_index);
            }
            if (sink->ring.Empty()) {
                HANDLE sleep_waits[3] = {sink->stop_event, sink->recover_event, sink->data_event};
                const DWORD sw        = WaitForMultipleObjects(3u, sleep_waits, FALSE, INFINITE);
                if (sw == WAIT_OBJECT_0) {
                    break;
                }
                if (sw != WAIT_OBJECT_0 + 2u) {
                    need_recover = true;
                    break;
                }
            }

            // Avoid starting an invalidated client even when data is already queued.
            if (WaitForSingleObject(sink->stop_event, 0u) == WAIT_OBJECT_0) break;
            if (WaitForSingleObject(sink->recover_event, 0u) == WAIT_OBJECT_0) {
                need_recover = true;
                break;
            }
            sink->resampler.Reset();
            sink->drift.Reset();
            sink->ramp.Reset(sink->params.Load().EffectiveGain());
            hr = client->Reset();
            BYTE* pre_buf = nullptr;
            if (SUCCEEDED(hr)) hr = render_client->GetBuffer(init_res.buffer_frames, &pre_buf);
            if (SUCCEEDED(hr)) hr = render_client->ReleaseBuffer(init_res.buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
            if (SUCCEEDED(hr)) hr = client->Start();
            if (FAILED(hr)) {
                sink->last_hr.store(hr, std::memory_order_release);
                need_recover = true;
                break;
            }

            sink->consumer_sleeping.store(false, std::memory_order_release);
            double consecutive_silent_ms = 0.0;
            uint32_t capture_rate_hz     = sink->resampler.InputSampleRateHz();
            int64_t last_tick_qpc        = QpcNow();
            const int64_t start_qpc      = last_tick_qpc;
            bool priming                 = true;
            bool should_stop_thread      = false;

            const bool use_render_event = init_res.used_event_callback && sink->render_event;
            if (!use_render_event && !poll_timer) {
                // Lazy high-resolution poll timer ONLY in polling fallback mode.
                poll_timer = CreateHighResPollTimer();
            }

            // Active RT hot loop: strictly ZERO heap allocation, ZERO blocking locks!
            {
                ::sr::audio::detail::ScopedRtHotPath rt_guard;

                while (!need_recover && !should_stop_thread) {
                    DWORD wr = WAIT_TIMEOUT;
                    if (use_render_event) {
                        HANDLE rt_waits[3] = {sink->stop_event, sink->recover_event, sink->render_event};
                        wr                 = WaitForMultipleObjects(3u, rt_waits, FALSE, 50u);
                    } else if (poll_timer) {
                        ArmHighResPollTimer(poll_timer, 4u);
                        HANDLE rt_waits[3] = {sink->stop_event, sink->recover_event, poll_timer};
                        wr                 = WaitForMultipleObjects(3u, rt_waits, FALSE, INFINITE);
                    } else {
                        HANDLE rt_waits[2] = {sink->stop_event, sink->recover_event};
                        wr                 = WaitForMultipleObjects(2u, rt_waits, FALSE, 4u);
                    }

                    if (wr == WAIT_OBJECT_0) {
                        should_stop_thread = true;
                        break;
                    }
                    if (wr == WAIT_OBJECT_0 + 1u || wr == WAIT_FAILED) {
                        need_recover = true;
                        break;
                    }

                    const int64_t now_qpc = QpcNow();
                    const double dt_ms    = QpcToMs(now_qpc - last_tick_qpc);
                    const double dt_sec   = (dt_ms > 0.0 && dt_ms < 500.0) ? (dt_ms * 0.001) : 0.005;

                    const RtParamBlock::Snapshot p_snap = sink->params.Load();
                    sink->ramp.SetTarget(p_snap.EffectiveGain());

                    // Lead is in output frames. Packet timestamps and input
                    // history use the capture clock, even for a 96 kHz sink.
                    const double lead_ms = (static_cast<double>(p_snap.lead_frames) * 1000.0) /
                                           static_cast<double>(fmt.sample_rate_hz);
                    const double max_age_ms = kStalenessTrimMs + lead_ms;
                    UINT32 padding = 0u;
                    hr = client->GetCurrentPadding(&padding);
                    if (FAILED(hr) || padding > init_res.buffer_frames ||
                        (padding == init_res.buffer_frames && dt_ms > kSilenceAutoStopMs)) {
                        sink->last_hr.store(FAILED(hr) ? hr : AUDCLNT_E_DEVICE_INVALIDATED, std::memory_order_release);
                        need_recover = true;
                        break;
                    }
                    const uint32_t avail = init_res.buffer_frames - padding;
                    if (avail == 0u) continue;
                    last_tick_qpc = now_qpc;
                    if (dt_ms > max_age_ms) {
                        sink->resampler.Reset();
                        sink->drift.Reset();
                    }

                    // 2. Pop packets from SPSC ring into StereoResampler, releasing pool slots immediately
                    bool saw_audio_packet = false;
                    RtPacketDesc desc{};
                    while (const RtPacketDesc* peek = sink->ring.Peek()) {
                        const bool stale = QpcToMs(now_qpc - static_cast<int64_t>(peek->qpc_timestamp)) > max_age_ms;
                        if (!stale && sink->resampler.AvailableInputFrames() + peek->frame_count >
                                      dsp::StereoResampler::kHistoryCap) break;
                        if (!sink->ring.TryPop(desc)) break;
                        if (stale) {
                            sink->capture->packet_pool.Release(desc.slot_index);
                            sink->overruns.fetch_add(1u, std::memory_order_relaxed);
                            continue;
                        }
                        if (desc.sample_rate >= 8000u && desc.sample_rate <= 384000u) {
                            capture_rate_hz = desc.sample_rate;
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

                    // 3. Subtract the full pending write from the queue estimate.
                    // init_res.latency_ms already includes the device buffer.
                    const double cap_frames_per_ms = static_cast<double>(capture_rate_hz) * 0.001;
                    const double target_ms = kTargetInputMs + lead_ms;
                    const double measured_ms = static_cast<double>(sink->resampler.AvailableInputFrames()) / cap_frames_per_ms -
                                               static_cast<double>(avail) * 1000.0 / static_cast<double>(fmt.sample_rate_hz);
                    // Bound the wait for short sounds with no next packet.
                    if (priming && measured_ms < target_ms - 5.0 && QpcToMs(now_qpc - start_qpc) < target_ms + 10.0) {
                        BYTE* silent = nullptr;
                        hr = render_client->GetBuffer(avail, &silent);
                        if (SUCCEEDED(hr)) hr = render_client->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
                        if (FAILED(hr)) {
                            sink->last_hr.store(hr, std::memory_order_release);
                            need_recover = true;
                        }
                        continue;
                    }
                    priming = false;
                    const double drift_ratio = sink->drift.Update(measured_ms, target_ms, dt_sec);
                    sink->drift_ratio_bits.store(std::bit_cast<uint32_t>(static_cast<float>(drift_ratio)),
                                                 std::memory_order_relaxed);
                    sink->latency_ms_bits.store(
                        std::bit_cast<uint32_t>(static_cast<float>(init_res.latency_ms + (std::max)(0.0, measured_ms))),
                        std::memory_order_relaxed);

                    // Process full `avail` in <= kMaxPacketFrames chunks so 192 kHz / large-buffer
                    // endpoints (> 2048 frames) never truncate or underrun.
                    uint32_t remaining = avail;
                    while (remaining > 0u && !need_recover) {
                        const uint32_t write_cap = (std::min)(remaining, kMaxPacketFrames);
                        remaining -= write_cap;

                        BYTE* render_buf = nullptr;
                        hr               = render_client->GetBuffer(write_cap, &render_buf);
                        if (FAILED(hr) || !render_buf) {
                            sink->last_hr.store(hr, std::memory_order_release);
                            need_recover = true;
                            break;
                        }

                        // Muted fast path: skip 32-tap FIR convolution, ramp, and format conversion completely!
                        const bool muted_fast = (sink->ramp.Current() == 0.0f && !sink->ramp.IsRamping());
                        uint32_t produced = 0u;
                        if (muted_fast) {
                            produced = sink->resampler.AdvanceMuted(write_cap, drift_ratio);
                            if (!saw_audio_packet) {
                                consecutive_silent_ms += (static_cast<double>(write_cap) * 1000.0) /
                                                         static_cast<double>(fmt.sample_rate_hz);
                            } else {
                                consecutive_silent_ms = 0.0;
                            }
                            hr = render_client->ReleaseBuffer(write_cap, AUDCLNT_BUFFERFLAGS_SILENT);
                        } else {
                            produced = sink->resampler.ReadOutputFrames(
                                sink->scratch->resampled, write_cap, drift_ratio);

                            bool block_audible = saw_audio_packet;
                            if (produced == 0u) {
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
                                    // Soft linear fade-out on the tail avoids an audible click on partial underrun
                                    // without attenuating the leading frames of short valid blocks.
                                    const uint32_t fade_n = (std::min)(produced / 2u, 16u);
                                    const uint32_t fade_start = produced - fade_n;
                                    const float inv_fade = 1.0f / static_cast<float>(fade_n + 1u);
                                    for (uint32_t f = 0; f < fade_n; ++f) {
                                        const float w = static_cast<float>(fade_n - f) * inv_fade;
                                        const size_t idx = static_cast<size_t>(fade_start + f) * 2u;
                                        sink->scratch->resampled[idx]      *= w;
                                        sink->scratch->resampled[idx + 1u] *= w;
                                    }
                                    std::memset(sink->scratch->resampled + static_cast<size_t>(produced) * 2u,
                                                0,
                                                static_cast<size_t>(write_cap - produced) * 2u * sizeof(float));
                                    if (saw_audio_packet) {
                                        sink->underruns.fetch_add(1u, std::memory_order_relaxed);
                                    }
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

                                    if (fmt.channels == 1u) {
                                        auto* mono = sink->scratch->gained;
                                        dsp::StereoToSurround(sink->scratch->gained, mono, write_cap, 1u);
                                        if (fmt.is_float32) {
                                            std::memcpy(render_buf, mono, static_cast<size_t>(write_cap) * sizeof(float));
                                        } else {
                                            dsp::FloatToPcm16(mono, reinterpret_cast<int16_t*>(render_buf), write_cap);
                                        }
                                    } else if (fmt.is_float32 && fmt.channels == 2u) {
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
                            }
                        }

                        if (FAILED(hr)) {
                            sink->last_hr.store(hr, std::memory_order_release);
                            need_recover = true;
                            break;
                        }

                        retry_ms = 0;
                        sink->frames_rendered.fetch_add(produced, std::memory_order_relaxed);
                    }

                    // 4. 500 ms digital silence auto-stop to sleep!
                    if (consecutive_silent_ms >= kSilenceAutoStopMs) {
                        break;
                    }
                }
            } // exit ScopedRtHotPath

            (void)client->Stop();

            if (should_stop_thread) {
                break;
            }
        }

        sink->state.store(SR_MIRROR_STATE_RECOVERING, std::memory_order_release);
        DrainSinkRingToPool(sink);
        sink->capture->sync_cluster.UnregisterSink(sink->mirror_id);
        render_client.Reset();
        client.Reset();

        if (!need_recover) {
            break;
        }
        InvalidateEndpointProbeCache(sink->device_id);
        if (WaitForSingleObject(sink->recover_event, 0u) == WAIT_OBJECT_0) {
            retry_ms = 0;
        } else {
            fail(sink->last_hr.load(std::memory_order_acquire));
        }
    }

    sink->consumer_sleeping.store(true, std::memory_order_release);
    DrainSinkRingToPool(sink);
    sink->state.store(SR_MIRROR_STATE_STOPPED, std::memory_order_release);

    if (poll_timer) {
        CloseHandle(poll_timer);
        poll_timer = nullptr;
    }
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
    uint32_t                     spread_ms;
    MirrorStreamFactory          streams;
    std::atomic<uint64_t>        next_mirror_id{1u};
    std::atomic<uint32_t>        active_count{0u};
    std::vector<CaptureSession*> captures;

    explicit Impl(uint32_t sync_cluster_ms, MirrorStreamFactory factory) noexcept
        : spread_ms(sync_cluster_ms), streams(factory) {
        if (!streams.capture) streams.capture = CreateProcessLoopbackCapture;
        if (!streams.render) streams.render = OpenRenderDevice;
    }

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
            cap->stop_requested.store(true, std::memory_order_release);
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
            delete s;
        }
        cap->owned_sinks.clear();
        cap->packet_pool.Shutdown();
        delete cap;
    }
};

MirrorEngine::MirrorEngine(uint32_t sync_cluster_ms, MirrorStreamFactory factory) noexcept
    : impl_(new (std::nothrow) Impl(sync_cluster_ms, factory)) {}

MirrorEngine::~MirrorEngine() noexcept {
    delete impl_;
    impl_ = nullptr;
}

Status MirrorEngine::StartMirror(
    const MirrorSpec&    spec,
    uint64_t&            out_mirror_id,
    const AudioSnapshot* initial_snapshot) noexcept {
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
        new_cap->streams      = impl_->streams;
        new_cap->include_tree = spec.include_tree;
        new_cap->sync_cluster.SetSpreadMs(impl_->spread_ms);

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
    sink->avoid_native_output = spec.avoid_native_output;
    sink->capture       = existing_cap;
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

    // Pre-reconcile against initial_snapshot before spawning RenderWorkerThreadProc so
    // avoid_native_output / missing-endpoint / follow-alias sinks never emit a duplicate burst on start.
    if (initial_snapshot != nullptr && !initial_snapshot->render_endpoints.empty()) {
        const bool follow = sink->device_id.empty();
        const EndpointInfo* target = nullptr;
        for (const auto& ep : initial_snapshot->render_endpoints) {
            if (ep.available && (follow ? ep.is_default_console :
                    detail::WideEqualsInsensitive(sink->device_id, ep.id))) {
                target = &ep;
                break;
            }
        }
        HRESULT init_hold = target ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        if (target) {
            sink->resolved_id = target->id;
            if (follow) {
                for (const auto* peer : existing_cap->owned_sinks) {
                    if (peer && detail::WideEqualsInsensitive(peer->device_id, target->id)) {
                        init_hold = S_FALSE;
                        break;
                    }
                }
            }
            if (init_hold == S_OK && sink->avoid_native_output &&
                SourceAppPlayingOnEndpoint(*initial_snapshot, existing_cap->target_pid, target->id)) {
                init_hold = S_FALSE;
            }
        }
        sink->hold_hr.store(init_hold, std::memory_order_release);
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
                out_stats.last_hr              = sink_hr != S_OK ? sink_hr : cap_hr;
                out_stats.state                = s->state.load(std::memory_order_acquire);
                if (FAILED(cap_hr) && out_stats.state == SR_MIRROR_STATE_RUNNING) {
                    out_stats.state = SR_MIRROR_STATE_RECOVERING;
                }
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
    AcquireSRWLockExclusive(&impl_->lock);
    impl_->spread_ms = spread_ms;
    for (CaptureSession* cap : impl_->captures) {
        cap->sync_cluster.SetSpreadMs(spread_ms);
    }
    ReleaseSRWLockExclusive(&impl_->lock);
}

void MirrorEngine::NotifyPowerResume() noexcept {
    ClearAllEndpointProbeCache();
    if (!impl_) {
        return;
    }
    AcquireSRWLockShared(&impl_->lock);
    for (CaptureSession* cap : impl_->captures) {
        if (!cap) continue;
        if (cap->recover_event) {
            cap->recover_requested.store(true, std::memory_order_release);
            SetEvent(cap->recover_event);
        }
        for (RenderSink* s : cap->owned_sinks) {
            if (s && s->recover_event) {
                SetEvent(s->recover_event);
            }
        }
    }
    ReleaseSRWLockShared(&impl_->lock);
}

void MirrorEngine::ReconcileEndpoints(const AudioSnapshot& snapshot,
                                      const std::vector<std::wstring>& invalidated) noexcept {
    if (!impl_) return;
    for (const auto& id : invalidated) InvalidateEndpointProbeCache(id);
    AcquireSRWLockExclusive(&impl_->lock);
    for (auto* cap : impl_->captures) {
        for (auto* sink : cap->owned_sinks) {
            const bool follow = sink->device_id.empty();
            const EndpointInfo* target = nullptr;
            for (const auto& ep : snapshot.render_endpoints) {
                if (ep.available && (follow ? ep.is_default_console :
                        detail::WideEqualsInsensitive(sink->device_id, ep.id))) {
                    target = &ep;
                    break;
                }
            }
            HRESULT hold = target ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            bool reopen = false;
            if (target) {
                const auto matches = [&](const std::wstring& id) {
                    return detail::WideEqualsInsensitive(id, target->id);
                };
                reopen = (!sink->resolved_id.empty() && !matches(sink->resolved_id)) ||
                         std::any_of(invalidated.begin(), invalidated.end(), matches);
                sink->resolved_id = target->id;
                if (follow) {
                    // The explicit sink owns this endpoint while both map to it.
                    for (const auto* peer : cap->owned_sinks) {
                        if (matches(peer->device_id)) hold = S_FALSE;
                    }
                    if (reopen) InvalidateEndpointProbeCache({});
                }
                if (sink->avoid_native_output &&
                    SourceAppPlayingOnEndpoint(snapshot, cap->target_pid, target->id)) {
                    hold = S_FALSE;
                }
            }
            const auto previous = sink->hold_hr.exchange(hold);
            if (previous != hold || (hold == S_OK && reopen)) SetEvent(sink->recover_event);
        }
        UpdateCaptureDemand(cap);
    }
    ReleaseSRWLockExclusive(&impl_->lock);
}

bool MirrorEngine::IsProcessLoopbackSupported() noexcept {
    return IsProcessLoopbackOsSupported();
}

} // namespace sr::audio::rt

#endif
