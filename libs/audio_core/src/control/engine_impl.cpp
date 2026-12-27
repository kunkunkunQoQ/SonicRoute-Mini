#include "sr_audio/engine.hpp"
#include "sr_audio/dsp.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <new>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>

#include "internal/com_runtime.hpp"
#include "internal/rt_assert.hpp"
#include "policy/audio_policy_config.hpp"
#include "policy/policy_config.hpp"
#include "realtime/mirror_engine.hpp"
#include "topology/audio_topology.hpp"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#if !defined(SR_AUDIO_ENABLE_RT_MIRROR) || (SR_AUDIO_ENABLE_RT_MIRROR != 0)
#define SR_INTERNAL_HAS_RT_MIRROR 1
#else
#define SR_INTERNAL_HAS_RT_MIRROR 0
#endif

namespace sr::audio {

namespace {

constexpr size_t   kMaxCommandQueueSize  = 256u;
constexpr uint32_t kBurstCoalesceMs      = 35u;
constexpr uint32_t kVolumeCoalesceMs     = 60u;
constexpr uint32_t kDefaultMeterMs       = 33u;
constexpr uint32_t kMinMeterMs           = 16u;
constexpr uint32_t kMaxMeterMs           = 250u;
constexpr uint32_t kMaxRecoveryRetries   = 6u;

// Win32 MOD_ALT / MOD_SHIFT compatible modifier flags for TrayWheelStep
constexpr uint32_t kWheelModAlt   = 0x0001u;
constexpr uint32_t kWheelModShift = 0x0004u;

HANDLE CreateAutoWaitableTimer() noexcept {
    HANDLE h = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS);
    if (!h) {
        h = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    return h;
}

void ArmOneShotTimer(HANDLE timer, uint32_t delay_ms) noexcept {
    if (!timer) {
        return;
    }
    const uint32_t clamped_ms = (delay_ms == 0u) ? 1u : delay_ms;
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(clamped_ms) * 10000LL;
    (void)SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
}

void DisarmTimer(HANDLE timer) noexcept {
    if (timer) {
        (void)CancelWaitableTimer(timer);
    }
}

uint64_t QueryQpcNow() noexcept {
    LARGE_INTEGER qpc{};
    (void)QueryPerformanceCounter(&qpc);
    return static_cast<uint64_t>(qpc.QuadPart);
}

float ClampUnit(float v) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

struct QueuedCommand {
    uint64_t     cmd_id = 0;
    AudioCommand cmd;
};

struct VolumeTargetSlot {
    bool         is_endpoint          = false;
    DataFlow     flow                 = DataFlow::Render;
    uint32_t     pid                  = 0;
    uint64_t     endpoint_hash        = 0;
    std::wstring endpoint_id;

    uint64_t     last_write_tick_ms   = 0;
    float        last_target_scalar   = -1.0f;
    bool         has_pending          = false;
    uint64_t     pending_cmd_id       = 0;
    uint32_t     pending_drag_version = 0;
    float        pending_scalar       = -1.0f;
    MuteOp       pending_mute_op      = MuteOp::Unchanged;
};

struct AppliedRouteRecord {
    uint32_t     pid               = 0;
    uint64_t     process_create_ft = 0;
    DataFlow     flow              = DataFlow::Render;
    std::wstring endpoint_id;
};

struct ActiveMirrorRecord {
    uint64_t     mirror_id = 0;
    uint32_t     pid       = 0;
    std::wstring endpoint_id;
};

} // namespace

struct AudioEngine::Impl {
    explicit Impl(const EngineConfig& cfg) noexcept
        : config_(cfg)
    {
        InitializeSRWLock(&snapshot_lock_);
        InitializeSRWLock(&queue_lock_);
        InitializeSRWLock(&route_mem_lock_);
        InitializeSRWLock(&mirror_lock_);
        for (uint32_t i = 0; i < kMaxPeakSlots; ++i) {
            peaks_[i].store(0.0f, std::memory_order_relaxed);
        }
    }

    ~Impl() noexcept {
        StopWorker();
#if SR_INTERNAL_HAS_RT_MIRROR
        {
            rt::MirrorEngine* me = mirror_engine_ptr_.exchange(nullptr, std::memory_order_acq_rel);
            if (me) {
                me->StopAll();
            }
            AcquireSRWLockExclusive(&mirror_lock_);
            mirror_engine_.reset();
            ReleaseSRWLockExclusive(&mirror_lock_);
        }
#endif
        {
            AcquireSRWLockExclusive(&snapshot_lock_);
            snapshot_.Reset();
            ReleaseSRWLockExclusive(&snapshot_lock_);
        }
    }

    Status StartWorker() noexcept {
        stop_event_.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        wake_event_.Reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        init_done_event_.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));

        coalesce_timer_.Reset(CreateAutoWaitableTimer());
        meter_timer_.Reset(CreateAutoWaitableTimer());
        vol_coalesce_timer_.Reset(CreateAutoWaitableTimer());
        recovery_timer_.Reset(CreateAutoWaitableTimer());

        if (!stop_event_.Valid() || !wake_event_.Valid() || !init_done_event_.Valid() ||
            !coalesce_timer_.Valid() || !meter_timer_.Valid() ||
            !vol_coalesce_timer_.Valid() || !recovery_timer_.Valid())
        {
            return Status::Internal;
        }

        // Publish empty baseline snapshot so LatestSnapshot() is never null
        AudioSnapshot* initial = new (std::nothrow) AudioSnapshot();
        if (!initial) {
            return Status::Internal;
        }
        initial->generation    = 0u;
        initial->timestamp_qpc = QueryQpcNow();
        snapshot_              = SnapshotPtr(initial, false);

        HANDLE hThread = CreateThread(nullptr, 0, &WorkerThreadProc, this, 0, nullptr);
        if (!hThread) {
            return Status::Internal;
        }
        worker_thread_.Reset(hThread);

        (void)WaitForSingleObject(init_done_event_.Get(), INFINITE);
        return init_status_;
    }

    void StopWorker() noexcept {
        if (stop_event_.Valid()) {
            SetEvent(stop_event_.Get());
        }
        if (worker_thread_.Valid()) {
            (void)WaitForSingleObject(worker_thread_.Get(), INFINITE);
            worker_thread_.Reset();
        }
    }

    SnapshotPtr LatestSnapshot() const noexcept {
        AcquireSRWLockShared(&snapshot_lock_);
        SnapshotPtr copy = snapshot_;
        ReleaseSRWLockShared(&snapshot_lock_);
        return copy;
    }

    float ReadPeak(uint64_t expected_generation, uint32_t peak_slot) const noexcept {
        if (peak_slot >= kMaxPeakSlots) {
            return 0.0f;
        }
        if (expected_generation != 0u &&
            peak_generation_.load(std::memory_order_acquire) != expected_generation)
        {
            return 0.0f;
        }
        return peaks_[peak_slot].load(std::memory_order_relaxed);
    }

    uint32_t ReadPeaksBatch(uint64_t expected_generation, float* out_peaks, uint32_t cap) const noexcept {
        if (!out_peaks || cap == 0u) {
            return 0u;
        }
        const uint64_t gen = peak_generation_.load(std::memory_order_acquire);
        if (expected_generation != 0u && gen != expected_generation) {
            return 0u;
        }
        const uint32_t avail = peak_slot_count_.load(std::memory_order_acquire);
        const uint32_t count = std::min(cap, std::min(avail, kMaxPeakSlots));
        for (uint32_t i = 0; i < count; ++i) {
            out_peaks[i] = peaks_[i].load(std::memory_order_relaxed);
        }
        return count;
    }

    bool HasActivePeakSignal() const noexcept {
        return has_active_peak_signal_.load(std::memory_order_relaxed);
    }

    uint64_t PostCommand(const AudioCommand& cmd) noexcept {
        const uint64_t id = next_cmd_id_.fetch_add(1u, std::memory_order_relaxed);

        AcquireSRWLockExclusive(&queue_lock_);
        if (drain_on_stop_) {
            ReleaseSRWLockExclusive(&queue_lock_);
            return 0u;
        }
        bool enqueued = false;

        // If queue is full, try in-place latest-value-wins replacement for volume drags
        if (cmd_queue_.size() >= kMaxCommandQueueSize) {
            if (cmd.kind == CommandKind::SetAppVolume || cmd.kind == CommandKind::SetEndpointVolume) {
                for (auto it = cmd_queue_.rbegin(); it != cmd_queue_.rend(); ++it) {
                    if (it->cmd.kind == cmd.kind && it->cmd.flow == cmd.flow) {
                        const bool same_target = (cmd.kind == CommandKind::SetAppVolume)
                            ? (it->cmd.pid == cmd.pid)
                            : detail::WideEqualsInsensitive(it->cmd.endpoint_id, cmd.endpoint_id);
                        if (same_target && it->cmd.mute_op == MuteOp::Unchanged && cmd.mute_op == MuteOp::Unchanged) {
                            it->cmd_id = id;
                            it->cmd    = cmd;
                            enqueued   = true;
                            break;
                        }
                    }
                }
            }
        } else {
            cmd_queue_.push_back(QueuedCommand{ id, cmd });
            enqueued = true;
        }
        ReleaseSRWLockExclusive(&queue_lock_);

        if (!enqueued) {
            return 0u;
        }

        if (wake_event_.Valid()) {
            SetEvent(wake_event_.Get());
        }
        return id;
    }

    void DrainAndStop() noexcept {
        AcquireSRWLockExclusive(&queue_lock_);
        drain_on_stop_ = true;
        ReleaseSRWLockExclusive(&queue_lock_);
        StopWorker();
    }

    void LoadRouteMemory(const RouteMemoryEntry* entries, size_t count) noexcept {
        AcquireSRWLockExclusive(&route_mem_lock_);
        route_memory_.clear();
        if (entries && count > 0u) {
            route_memory_.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                if (entries[i].app_identity_key.empty() || entries[i].endpoint_id.empty()) {
                    continue;
                }
                RouteMemoryEntry norm{};
                norm.app_identity_key = entries[i].app_identity_key;
                norm.flow             = entries[i].flow;
                norm.endpoint_id      = policy::UnpackDeviceId(entries[i].endpoint_id);
                if (!norm.endpoint_id.empty()) {
                    route_memory_.push_back(std::move(norm));
                }
            }
        }
        ReleaseSRWLockExclusive(&route_mem_lock_);

        route_memory_loaded_flag_.store(true, std::memory_order_release);
        if (wake_event_.Valid()) {
            SetEvent(wake_event_.Get());
        }
    }

    void ExportRouteMemory(std::vector<RouteMemoryEntry>& out) const noexcept {
        AcquireSRWLockShared(&route_mem_lock_);
        out = route_memory_;
        ReleaseSRWLockShared(&route_mem_lock_);
    }

#if SR_INTERNAL_HAS_RT_MIRROR
    rt::MirrorEngine* EnsureMirrorEngine() noexcept {
        rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire);
        if (me) {
            return me;
        }
        AcquireSRWLockExclusive(&mirror_lock_);
        if (!mirror_engine_) {
            mirror_engine_.reset(new (std::nothrow) rt::MirrorEngine(config_.sync_cluster_ms));
            mirror_engine_ptr_.store(mirror_engine_.get(), std::memory_order_release);
        }
        me = mirror_engine_.get();
        ReleaseSRWLockExclusive(&mirror_lock_);
        return me;
    }
#endif

    uint32_t ActiveMirrorCount() const noexcept {
#if SR_INTERNAL_HAS_RT_MIRROR
        rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire);
        return me ? me->ActiveMirrorCount() : 0u;
#else
        return 0u;
#endif
    }

    Status StartMirror(const MirrorSpec& spec, uint64_t& out_mirror_id) noexcept {
        out_mirror_id = 0u;
#if SR_INTERNAL_HAS_RT_MIRROR
        MirrorSpec normalized = spec;
        normalized.target_device_id = policy::UnpackDeviceId(spec.target_device_id);
        if (!spec.target_device_id.empty() && normalized.target_device_id.empty()) {
            return Status::InvalidArg;
        }

        rt::MirrorEngine* me = EnsureMirrorEngine();
        if (!me) {
            return Status::Internal;
        }

        // Never hold mirror_lock_ across StartMirror (which spawns threads and waits up to 3s).
        const SnapshotPtr initial_snap = LatestSnapshot();
        const Status st = me->StartMirror(normalized, out_mirror_id, initial_snap.Get());
        if (st == Status::Ok && out_mirror_id != 0u) {
            AcquireSRWLockExclusive(&mirror_lock_);
            active_mirrors_.push_back(ActiveMirrorRecord{
                out_mirror_id,
                spec.target_pid,
                std::move(normalized.target_device_id)
            });
            ReleaseSRWLockExclusive(&mirror_lock_);

            mirror_state_dirty_.store(true, std::memory_order_release);
            if (wake_event_.Valid()) {
                SetEvent(wake_event_.Get());
            }
            EmitEvent(static_cast<uint32_t>(EventMask::MirrorState), CurrentGeneration(), 0);
        }
        return st;
#else
        (void)spec;
        return Status::NotSupported;
#endif
    }

    Status UpdateMirrorGain(uint64_t mirror_id, float gain, bool muted) noexcept {
#if SR_INTERNAL_HAS_RT_MIRROR
        rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire);
        return me ? me->UpdateMirrorGain(mirror_id, gain, muted) : Status::DeviceNotFound;
#else
        (void)mirror_id;
        (void)gain;
        (void)muted;
        return Status::NotSupported;
#endif
    }

    Status GetMirrorStats(uint64_t mirror_id, MirrorStats& out_stats) const noexcept {
#if SR_INTERNAL_HAS_RT_MIRROR
        rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire);
        if (!me) {
            out_stats = MirrorStats{};
            return Status::DeviceNotFound;
        }
        return me->GetMirrorStats(mirror_id, out_stats);
#else
        (void)mirror_id;
        out_stats = MirrorStats{};
        return Status::NotSupported;
#endif
    }

    void StopMirror(uint64_t mirror_id) noexcept {
#if SR_INTERNAL_HAS_RT_MIRROR
        {
            AcquireSRWLockExclusive(&mirror_lock_);
            active_mirrors_.erase(
                std::remove_if(active_mirrors_.begin(), active_mirrors_.end(),
                    [mirror_id](const ActiveMirrorRecord& r) noexcept { return r.mirror_id == mirror_id; }),
                active_mirrors_.end());
            ReleaseSRWLockExclusive(&mirror_lock_);
        }

        // StopMirror joins render/capture threads; run outside mirror_lock_.
        if (rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire)) {
            me->StopMirror(mirror_id);
        }

        mirror_state_dirty_.store(true, std::memory_order_release);
        if (wake_event_.Valid()) {
            SetEvent(wake_event_.Get());
        }
        EmitEvent(static_cast<uint32_t>(EventMask::MirrorState), CurrentGeneration(), 0);
#else
        (void)mirror_id;
#endif
    }

    // ==================== MTA Worker Thread Logic ====================

    static DWORD WINAPI WorkerThreadProc(LPVOID param) noexcept {
        auto* self = static_cast<Impl*>(param);
        if (self) {
            self->WorkerMain();
        }
        return 0u;
    }

    uint64_t CurrentGeneration() const noexcept {
        return peak_generation_.load(std::memory_order_acquire);
    }

    void EmitEvent(uint32_t mask, uint64_t generation, int32_t hr_or_detail) noexcept {
        if (config_.on_event && mask != 0u) {
            config_.on_event(config_.user_ctx, mask, generation, hr_or_detail);
        }
    }

    void EmitCommandResult(const CommandResult& res) noexcept {
        if (config_.on_command_result) {
            config_.on_command_result(config_.user_ctx, res);
        }
        EmitEvent(static_cast<uint32_t>(EventMask::CommandCompleted), CurrentGeneration(), res.hresult);
    }

    bool HasSavedRouteMemory() const noexcept {
        AcquireSRWLockShared(&route_mem_lock_);
        const bool non_empty = !route_memory_.empty();
        ReleaseSRWLockShared(&route_mem_lock_);
        return non_empty;
    }

    topology::WatchMode DesiredWatchMode() const noexcept {
        if (endpoint_watch_active_ || metering_active_) {
            return topology::WatchMode::Full;
        }
        if (config_.watch_sessions_on_idle || HasSavedRouteMemory() || ActiveMirrorCount() != 0u) {
            return topology::WatchMode::SessionCreation;
        }
        return topology::WatchMode::None;
    }

    void ReconcileWatchMode(bool force_rebuild = false) noexcept {
        const topology::WatchMode prev    = topology_.CurrentWatchMode();
        const topology::WatchMode desired = DesiredWatchMode();
        const bool metering_changed       = (topology_.IsMeteringEnabled() != metering_active_);
        const bool metering_turned_on     = metering_active_ && !topology_.IsMeteringEnabled();

        if (metering_changed) {
            topology_.SetMeteringEnabled(metering_active_);
        }
        if (prev != desired) {
            topology_.SetWatchMode(desired);
        }

        // Only rebuild when upgrading watch mode or turning metering ON (to bind COM watches/meters).
        // Downgrading (e.g. Full -> SessionCreation on panel close) detaches watches in-place with zero rebuild.
        const bool upgraded = static_cast<uint8_t>(desired) > static_cast<uint8_t>(prev);
        if (force_rebuild || upgraded || metering_turned_on) {
            PerformRebuild(false, false);
        }
    }

    void UpdateMeterTimerGate() noexcept {
        const bool should_meter = metering_active_ &&
            (topology_.ActiveMeterableCount() > 0u || ActiveMirrorCount() > 0u);

        if (should_meter) {
            if (!meter_timer_armed_) {
                ArmOneShotTimer(meter_timer_.Get(), meter_interval_ms_);
                meter_timer_armed_ = true;
            }
        } else {
            if (meter_timer_armed_) {
                DisarmTimer(meter_timer_.Get());
                meter_timer_armed_ = false;
            }
            const uint32_t slots = std::min(peak_slot_count_.load(std::memory_order_relaxed), kMaxPeakSlots);
            for (uint32_t i = 0; i < slots; ++i) {
                peaks_[i].store(0.0f, std::memory_order_relaxed);
            }
            has_active_peak_signal_.store(false, std::memory_order_relaxed);
        }
    }

    void PublishSnapshot(AudioSnapshot* new_snap, uint32_t extra_events, bool keep_peaks = false) noexcept {
        if (!new_snap) {
            return;
        }

        const uint64_t gen            = next_generation_++;
        new_snap->generation          = gen;
        new_snap->timestamp_qpc       = QueryQpcNow();
        new_snap->active_mirror_count = ActiveMirrorCount();
        new_snap->foreground_pid      = foreground_pid_.load(std::memory_order_relaxed);

        // Attach active forwarded mirror sink IDs onto matching AppAudioInfo entries
        for (auto& app : new_snap->apps) {
            app.mirror_sink_ids.clear();
        }
        {
            AcquireSRWLockShared(&mirror_lock_);
            if (!active_mirrors_.empty()) {
                for (auto& app : new_snap->apps) {
                    if (app.is_system_sounds || app.pid == 0u) continue;
                    for (const auto& rec : active_mirrors_) {
                        if (rec.pid == app.pid && !rec.endpoint_id.empty()) {
                            app.mirror_sink_ids.push_back(rec.endpoint_id);
                        }
                    }
                }
            }
            ReleaseSRWLockShared(&mirror_lock_);
        }

        // Reset lock-free peak slots only when slot layout may have changed (not on Volumes-only refresh)
        const uint32_t old_slots = std::min(peak_slot_count_.load(std::memory_order_relaxed), kMaxPeakSlots);
        const uint32_t new_slots = std::min(new_snap->total_peak_slots, kMaxPeakSlots);
        if (!keep_peaks || new_slots != old_slots) {
            const uint32_t clear_n = std::max(old_slots, new_slots);
            for (uint32_t i = 0; i < clear_n; ++i) {
                peaks_[i].store(0.0f, std::memory_order_relaxed);
            }
        }
        peak_slot_count_.store(new_slots, std::memory_order_release);
        peak_generation_.store(gen, std::memory_order_release);

        SnapshotPtr old_snap;
        {
            AcquireSRWLockExclusive(&snapshot_lock_);
            old_snap  = std::move(snapshot_);
            snapshot_ = SnapshotPtr(new_snap, false);
            ReleaseSRWLockExclusive(&snapshot_lock_);
        }
        old_snap.Reset(); // Release old snapshot outside lock

        const int32_t hr_detail = new_snap->last_hr;
        EmitEvent(static_cast<uint32_t>(EventMask::SnapshotChanged) | extra_events, gen, hr_detail);
        UpdateMeterTimerGate();
    }

    void QueueTopologyRefresh(uint32_t dirty) noexcept {
        pending_dirty_ |= dirty;
        if (!coalesce_armed_) {
            ArmOneShotTimer(coalesce_timer_.Get(), kBurstCoalesceMs);
            coalesce_armed_ = true;
        }
    }

    void ScheduleRecovery(HRESULT fault_hr) noexcept {
        app_policy_.Reset();
        sys_policy_.Reset();
        if (fault_hr == AUDCLNT_E_SERVICE_NOT_RUNNING || fault_hr == RPC_E_DISCONNECTED ||
            fault_hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE)) {
            service_disconnected_ = true;
        }
        if (recovery_timer_armed_) return;
        EmitEvent(static_cast<uint32_t>(EventMask::EngineFault), CurrentGeneration(), static_cast<int32_t>(fault_hr));
        // Attempt 0 waits 500ms (never 1ms), backing off up to a steady-state 10s probe so slow
        // audio driver/service restarts can never permanently wedge the engine.
        const uint32_t delay_ms = (recovery_attempt_ < 20u)
            ? std::min<uint32_t>((recovery_attempt_ + 1u) * 500u, 10000u)
            : 10000u;
        ArmOneShotTimer(recovery_timer_.Get(), delay_ms);
        if (recovery_attempt_ < 100u) {
            ++recovery_attempt_;
        }
        recovery_timer_armed_ = true;
    }

    void RunRecoveryAttempt() noexcept {
        if (!recovery_timer_armed_) return;
        recovery_timer_armed_ = false;
        const HRESULT hr = topology_.Recover();
        if (FAILED(hr)) {
            ScheduleRecovery(hr);
        } else {
            PerformRebuild(false, true);
        }
    }

    bool EndpointIsActiveInSnapshot(const AudioSnapshot& snap, DataFlow flow, std::wstring_view endpoint_id) const noexcept {
        const auto& list = (flow == DataFlow::Capture) ? snap.capture_endpoints : snap.render_endpoints;
        for (const auto& ep : list) {
            if (detail::WideEqualsInsensitive(ep.id, endpoint_id)) {
                return true;
            }
        }
        return false;
    }

    bool ApplySavedRouteMemory(AudioSnapshot& snap, const std::vector<std::wstring>& arrived) noexcept {
        std::vector<RouteMemoryEntry> mem_copy;
        {
            AcquireSRWLockShared(&route_mem_lock_);
            if (route_memory_.empty()) {
                ReleaseSRWLockShared(&route_mem_lock_);
                return false;
            }
            mem_copy = route_memory_;
            ReleaseSRWLockShared(&route_mem_lock_);
        }

        // Prune dead PIDs from applied_routes_
        applied_routes_.erase(
            std::remove_if(applied_routes_.begin(), applied_routes_.end(),
                [&](const AppliedRouteRecord& rec) noexcept {
                    for (const auto& app : snap.apps) {
                        if (!app.is_system_sounds && app.pid == rec.pid &&
                            app.process_create_ft == rec.process_create_ft)
                        {
                            return false;
                        }
                    }
                    return true;
                }),
            applied_routes_.end());

        // A new headset must not undo a manual override on an unrelated device.
        if (!arrived.empty()) {
            applied_routes_.erase(
                std::remove_if(applied_routes_.begin(), applied_routes_.end(),
                    [&](const AppliedRouteRecord& rec) noexcept {
                        return std::any_of(arrived.begin(), arrived.end(), [&](const auto& id) {
                            return detail::WideEqualsInsensitive(id, rec.endpoint_id);
                        });
                    }),
                applied_routes_.end());
        }

        bool any_applied = false;
        for (auto& app : snap.apps) {
            if (app.is_system_sounds || app.pid == 0u || app.app_identity_key.empty() ||
                HasFlag(app.diagnostics, DiagnosticFlags::ProtectedProcessFallback))
            {
                continue;
            }

            for (const auto& rule : mem_copy) {
                if (!detail::WideEqualsInsensitive(app.app_identity_key, rule.app_identity_key)) {
                    continue;
                }
                const bool has_flow = (rule.flow == DataFlow::Capture) ? app.has_capture_session : app.has_render_session;
                if (!has_flow) {
                    continue;
                }
                if (!EndpointIsActiveInSnapshot(snap, rule.flow, rule.endpoint_id)) {
                    continue;
                }

                // Already routed to the saved endpoint? Record as applied and skip write.
                const std::wstring& cur_route = (rule.flow == DataFlow::Capture) ? app.routed_capture_id : app.routed_render_id;
                if (detail::WideEqualsInsensitive(cur_route, rule.endpoint_id)) {
                    bool tracked = false;
                    for (const auto& rec : applied_routes_) {
                        if (rec.pid == app.pid && rec.process_create_ft == app.process_create_ft && rec.flow == rule.flow) {
                            tracked = true;
                            break;
                        }
                    }
                    if (!tracked) {
                        applied_routes_.push_back(AppliedRouteRecord{ app.pid, app.process_create_ft, rule.flow, rule.endpoint_id });
                    }
                    continue;
                }

                // If we already auto-applied for this process instance and user manually changed it, don't fight them
                bool already_applied = false;
                for (const auto& rec : applied_routes_) {
                    if (rec.pid == app.pid && rec.process_create_ft == app.process_create_ft && rec.flow == rule.flow) {
                        already_applied = true;
                        break;
                    }
                }
                if (already_applied) {
                    continue;
                }

                if (SUCCEEDED(app_policy_.SetPersistedEndpoint(app.pid, rule.flow, rule.endpoint_id))) {
                    if (rule.flow == DataFlow::Capture) {
                        app.routed_capture_id = rule.endpoint_id;
                    } else {
                        app.routed_render_id = rule.endpoint_id;
                    }
                    applied_routes_.push_back(AppliedRouteRecord{ app.pid, app.process_create_ft, rule.flow, rule.endpoint_id });
                    any_applied = true;
                }
            }
        }

        return any_applied;
    }

    std::vector<uint32_t> CollectMirrorSourcePids(const AudioSnapshot* prev) const noexcept {
        std::vector<uint32_t> sources;
        auto add_unique = [&](uint32_t pid) {
            if (pid != 0u && std::find(sources.begin(), sources.end(), pid) == sources.end()) {
                sources.push_back(pid);
            }
        };
        AcquireSRWLockShared(&mirror_lock_);
        for (const auto& rec : active_mirrors_) {
            add_unique(rec.pid);
        }
        ReleaseSRWLockShared(&mirror_lock_);

        // Also include sibling PIDs of mirrored apps (e.g. Chrome/Discord multi-process trees)
        // so SessionEventsCallback & active_render_ids track native output across the whole app.
        if (prev && !sources.empty()) {
            const size_t base_n = sources.size();
            for (size_t i = 0; i < base_n; ++i) {
                const uint32_t pid = sources[i];
                for (const auto& app : prev->apps) {
                    if (app.is_system_sounds) continue;
                    bool match = (app.pid == pid);
                    if (!match) {
                        for (uint32_t sib : app.sibling_pids) {
                            if (sib == pid) { match = true; break; }
                        }
                    }
                    if (match) {
                        add_unique(app.pid);
                        for (uint32_t sib : app.sibling_pids) {
                            add_unique(sib);
                        }
                    }
                }
            }
        }
        return sources;
    }

    bool PerformVolumesFastRefresh() noexcept {
        const auto previous = LatestSnapshot();
        if (!previous || previous->generation == 0u) {
            return false;
        }
        AudioSnapshot* next = new (std::nothrow) AudioSnapshot();
        if (!next) {
            return false;
        }
        next->default_render_id  = previous->default_render_id;
        next->default_capture_id = previous->default_capture_id;
        next->render_endpoints   = previous->render_endpoints;
        next->capture_endpoints  = previous->capture_endpoints;
        next->apps               = previous->apps;
        next->total_peak_slots   = previous->total_peak_slots;
        next->all_mics_muted     = previous->all_mics_muted;
        next->any_mic_present    = previous->any_mic_present;
        const HRESULT hr = topology_.RefreshVolumesFast(*next);
        if (FAILED(hr)) {
            delete next;
            if (detail::IsAudioServiceFault(hr)) {
                ScheduleRecovery(hr);
                return true; // Recovery scheduled; do not fall through to immediate rebuild
            }
            return false; // Device invalidated -> caller falls back to full PerformRebuild
        }
        next->last_hr = static_cast<int32_t>(hr);
        PublishSnapshot(next, 0u, true /* keep_peaks */);
        return true;
    }

    bool PerformSessionsFastRebuild(bool refresh_endpoint_volumes, bool check_route_memory) noexcept {
        const auto previous = LatestSnapshot();
        if (!previous || previous->generation == 0u) {
            return false;
        }
        if (topology_.CurrentWatchMode() != DesiredWatchMode() ||
            topology_.IsMeteringEnabled() != metering_active_) {
            return false;
        }

        AudioSnapshot* next = new (std::nothrow) AudioSnapshot();
        if (!next) {
            return false;
        }

        topology_.SetMirrorSources(CollectMirrorSourcePids(previous.Get()));
        const HRESULT hr = topology_.RebuildSessionsFast(*previous, *next, app_policy_, refresh_endpoint_volumes);
        if (FAILED(hr)) {
            delete next;
            if (detail::IsAudioServiceFault(hr)) {
                ScheduleRecovery(hr);
                return true;
            }
            return false;
        }

        next->last_hr = static_cast<int32_t>(hr);
        if (check_route_memory) {
            (void)ApplySavedRouteMemory(*next, {});
        }
#if SR_INTERNAL_HAS_RT_MIRROR
        if (rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire)) {
            me->ReconcileEndpoints(*next, {});
        }
#endif
        PublishSnapshot(next, 0u, false);
        return true;
    }

    void PerformRebuild(bool device_activated, bool check_route_memory) noexcept {
        topology_.SetMeteringEnabled(metering_active_);
        topology_.SetWatchMode(DesiredWatchMode());

        AudioSnapshot* next = new (std::nothrow) AudioSnapshot();
        if (!next) {
            return;
        }

        const auto previous = LatestSnapshot();
        topology_.SetMirrorSources(CollectMirrorSourcePids(previous.Get()));
        const HRESULT hr = topology_.RebuildSnapshot(*next, app_policy_);
        if (FAILED(hr)) {
            delete next;
            if (detail::IsAudioServiceFault(hr)) {
                ScheduleRecovery(hr);
            } else {
                EmitEvent(static_cast<uint32_t>(EventMask::EngineFault), CurrentGeneration(), static_cast<int32_t>(hr));
            }
            return;
        }

        // Only a complete, usable snapshot ends a recovery sequence.
        if (recovery_timer_armed_) {
            DisarmTimer(recovery_timer_.Get());
            recovery_timer_armed_ = false;
        }
        recovery_attempt_ = 0u;
        next->last_hr = static_cast<int32_t>(hr);

        const auto changes = topology_.CollectChanges(*previous, *next);
        if (check_route_memory || device_activated || !changes.arrived.empty()) {
            (void)ApplySavedRouteMemory(*next, changes.arrived);
        }

#if SR_INTERNAL_HAS_RT_MIRROR
        if (rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire)) {
            me->ReconcileEndpoints(*next, changes.invalidated);
            // The service may come back with identical endpoint IDs while
            // an old event-driven capture client is still asleep.
            if (service_disconnected_) me->NotifyPowerResume();
        }
#endif
        service_disconnected_ = false;

        // Check if diagnostic flags changed relative to current snapshot
        uint32_t extra_events = 0u;
        {
            const auto& prev = previous;
            if (prev) {
                uint32_t prev_diag = 0u;
                for (const auto& e : prev->render_endpoints)  prev_diag |= static_cast<uint32_t>(e.diagnostics);
                for (const auto& e : prev->capture_endpoints) prev_diag |= static_cast<uint32_t>(e.diagnostics);
                for (const auto& a : prev->apps)              prev_diag |= static_cast<uint32_t>(a.diagnostics);

                uint32_t cur_diag = 0u;
                for (const auto& e : next->render_endpoints)  cur_diag |= static_cast<uint32_t>(e.diagnostics);
                for (const auto& e : next->capture_endpoints) cur_diag |= static_cast<uint32_t>(e.diagnostics);
                for (const auto& a : next->apps)              cur_diag |= static_cast<uint32_t>(a.diagnostics);

                if (prev_diag != cur_diag) {
                    extra_events |= static_cast<uint32_t>(EventMask::DiagnosticsChanged);
                }
            }
        }

        PublishSnapshot(next, extra_events, false);
    }

    // ==================== Volume Coalescer (Leading-Edge + 60 ms Window) ====================

    VolumeTargetSlot& FindOrCreateVolumeSlot(const AudioCommand& cmd) noexcept {
        const bool is_ep = (cmd.kind == CommandKind::SetEndpointVolume);
        const std::wstring short_id = is_ep ? policy::UnpackDeviceId(cmd.endpoint_id) : std::wstring{};
        const uint64_t hash         = is_ep ? HashWideInsensitive(short_id.c_str()) : 0u;

        for (auto& slot : vol_slots_) {
            if (slot.is_endpoint == is_ep && slot.flow == cmd.flow) {
                if (is_ep) {
                    if (slot.endpoint_hash == hash && detail::WideEqualsInsensitive(slot.endpoint_id, short_id)) {
                        return slot;
                    }
                } else if (slot.pid == cmd.pid) {
                    return slot;
                }
            }
        }

        if (vol_slots_.size() > 32u) {
            const uint64_t now_ms = GetTickCount64();
            vol_slots_.erase(
                std::remove_if(vol_slots_.begin(), vol_slots_.end(),
                    [now_ms](const VolumeTargetSlot& s) noexcept {
                        return !s.has_pending && (now_ms - s.last_write_tick_ms > 5000u);
                    }),
                vol_slots_.end());
        }

        VolumeTargetSlot fresh{};
        fresh.is_endpoint   = is_ep;
        fresh.flow          = cmd.flow;
        fresh.pid           = is_ep ? 0u : cmd.pid;
        fresh.endpoint_hash = hash;
        fresh.endpoint_id   = short_id;
        vol_slots_.push_back(std::move(fresh));
        return vol_slots_.back();
    }

    void ExecuteVolumeWrite(
        VolumeTargetSlot& slot,
        uint64_t          cmd_id,
        uint32_t          drag_version,
        float             scalar,
        MuteOp            mute_op,
        uint64_t          now_ms) noexcept
    {
        float actual_scalar = 0.0f;
        bool  actual_muted  = false;
        HRESULT hr          = S_OK;

        if (slot.is_endpoint) {
            hr = topology_.SetEndpointVolume(slot.endpoint_id, slot.flow, scalar, mute_op, actual_scalar, actual_muted);
        } else {
            hr = topology_.SetAppVolume(slot.pid, slot.flow, scalar, mute_op, actual_scalar, actual_muted);
        }

        slot.last_write_tick_ms = now_ms;
        if (SUCCEEDED(hr)) {
            slot.last_target_scalar = actual_scalar;
        } else if (scalar >= 0.0f) {
            slot.last_target_scalar = ClampUnit(scalar);
        }
        slot.has_pending        = false;
        slot.pending_drag_version = 0u;
        slot.pending_scalar     = -1.0f;
        slot.pending_mute_op    = MuteOp::Unchanged;

        CommandResult res{};
        res.kind          = slot.is_endpoint ? CommandKind::SetEndpointVolume : CommandKind::SetAppVolume;
        res.cmd_id        = cmd_id;
        res.drag_version  = drag_version;
        res.status        = detail::StatusFromHResult(hr);
        res.hresult       = static_cast<int32_t>(hr);
        res.actual_scalar = actual_scalar;
        res.actual_muted  = actual_muted;
        EmitCommandResult(res);

        if (FAILED(hr) && detail::IsAudioServiceFault(hr)) {
            ScheduleRecovery(hr);
        } else if (SUCCEEDED(hr)) {
            // Schedule coalesced snapshot update so Snapshot reflects new volume/mute cleanly
            QueueTopologyRefresh(topology::DirtyBits::Volumes);
        }
    }

    void RearmVolumeCoalesceTimer(uint64_t now_ms) noexcept {
        uint64_t min_remaining = UINT64_MAX;
        for (const auto& slot : vol_slots_) {
            if (!slot.has_pending) {
                continue;
            }
            const uint64_t due = slot.last_write_tick_ms + kVolumeCoalesceMs;
            const uint64_t rem = (due > now_ms) ? (due - now_ms) : 1u;
            if (rem < min_remaining) {
                min_remaining = rem;
            }
        }

        if (min_remaining != UINT64_MAX) {
            ArmOneShotTimer(vol_coalesce_timer_.Get(), static_cast<uint32_t>(std::min<uint64_t>(min_remaining, kVolumeCoalesceMs)));
            vol_timer_armed_ = true;
        } else if (vol_timer_armed_) {
            DisarmTimer(vol_coalesce_timer_.Get());
            vol_timer_armed_ = false;
        }
    }

    void HandleVolumeCommand(uint64_t cmd_id, const AudioCommand& cmd) noexcept {
        const uint64_t now_ms = GetTickCount64();
        VolumeTargetSlot& slot = FindOrCreateVolumeSlot(cmd);

        const bool is_leading_edge = (slot.last_write_tick_ms == 0u) ||
                                     (now_ms - slot.last_write_tick_ms >= kVolumeCoalesceMs);
        const bool is_mute_change  = (cmd.mute_op != MuteOp::Unchanged);

        if (is_leading_edge || is_mute_change) {
            // Merge any pending scalar if this command only changes mute
            float  eff_scalar = (cmd.scalar >= 0.0f) ? cmd.scalar : (slot.has_pending ? slot.pending_scalar : -1.0f);
            MuteOp eff_mute   = (cmd.mute_op != MuteOp::Unchanged) ? cmd.mute_op
                                                                   : (slot.has_pending ? slot.pending_mute_op : MuteOp::Unchanged);
            const uint32_t eff_drag = slot.has_pending ? std::max(slot.pending_drag_version, cmd.drag_version) : cmd.drag_version;
            ExecuteVolumeWrite(slot, cmd_id, eff_drag, eff_scalar, eff_mute, now_ms);
            RearmVolumeCoalesceTimer(now_ms);
            return;
        }

        // Trailing-edge coalescing within 60 ms window (latest-value-wins + monotonic drag_version)
        slot.has_pending          = true;
        slot.pending_cmd_id       = cmd_id;
        slot.pending_drag_version = std::max(slot.pending_drag_version, cmd.drag_version);
        if (cmd.scalar >= 0.0f) {
            slot.pending_scalar     = cmd.scalar;
            slot.last_target_scalar = ClampUnit(cmd.scalar);
        }
        RearmVolumeCoalesceTimer(now_ms);
    }

    void FlushVolumeCoalescer() noexcept {
        vol_timer_armed_ = false;
        const uint64_t now_ms = GetTickCount64();

        for (auto& slot : vol_slots_) {
            if (slot.has_pending && (now_ms >= slot.last_write_tick_ms + kVolumeCoalesceMs)) {
                ExecuteVolumeWrite(
                    slot,
                    slot.pending_cmd_id,
                    slot.pending_drag_version,
                    slot.pending_scalar,
                    slot.pending_mute_op,
                    now_ms);
            }
        }

        // Prune idle slots if table grew large
        if (vol_slots_.size() > 32u) {
            vol_slots_.erase(
                std::remove_if(vol_slots_.begin(), vol_slots_.end(),
                    [now_ms](const VolumeTargetSlot& s) noexcept {
                        return !s.has_pending && (now_ms - s.last_write_tick_ms > 5000u);
                    }),
                vol_slots_.end());
        }

        RearmVolumeCoalesceTimer(now_ms);
    }

    // ==================== Command Execution ====================

    void HandleSetAppRoute(uint64_t cmd_id, const AudioCommand& cmd) noexcept {
        CommandResult res{};
        res.kind         = cmd.kind;
        res.cmd_id       = cmd_id;
        res.drag_version = cmd.drag_version;

        if (cmd.pid == 0u) {
            res.status  = Status::NotRoutable;
            res.hresult = E_INVALIDARG;
            EmitCommandResult(res);
            return;
        }

        const std::wstring target_short = policy::UnpackDeviceId(cmd.endpoint_id);
        std::vector<uint32_t> target_pids;
        target_pids.push_back(cmd.pid);

        std::wstring identity_key = cmd.app_identity_key;
        bool is_protected         = false;

        SnapshotPtr snap = LatestSnapshot();
        if (snap) {
            for (const auto& app : snap->apps) {
                if (!app.is_system_sounds && app.pid == cmd.pid) {
                    if (identity_key.empty()) {
                        identity_key = app.app_identity_key;
                    }
                    is_protected = HasFlag(app.diagnostics, DiagnosticFlags::ProtectedProcessFallback);
                    if (cmd.bool_flag_a) { // propagate_siblings
                        for (uint32_t sib : app.sibling_pids) {
                            if (sib != 0u && sib != cmd.pid) {
                                target_pids.push_back(sib);
                            }
                        }
                    }
                    break;
                }
            }
        }

        HRESULT final_hr = S_OK;
        for (uint32_t pid : target_pids) {
            const HRESULT hr = app_policy_.SetPersistedEndpoint(pid, cmd.flow, target_short);
            if (pid == cmd.pid && FAILED(hr)) {
                // A sibling's success cannot stand in for the selected process.
                final_hr = hr;
                break;
            }
            if (FAILED(hr)) {
                final_hr = S_FALSE;
            }
        }

        res.status  = final_hr == S_FALSE ? Status::PartialOrUnsaved : detail::StatusFromHResult(final_hr);
        res.hresult = static_cast<int32_t>(final_hr);

        if (SUCCEEDED(final_hr) && cmd.bool_flag_b && !identity_key.empty() && !is_protected) {
            // Update route memory
            AcquireSRWLockExclusive(&route_mem_lock_);
            auto it = std::find_if(route_memory_.begin(), route_memory_.end(),
                [&](const RouteMemoryEntry& e) noexcept {
                    return e.flow == cmd.flow && detail::WideEqualsInsensitive(e.app_identity_key, identity_key);
                });
            if (target_short.empty()) {
                if (it != route_memory_.end()) {
                    route_memory_.erase(it);
                }
            } else {
                if (it != route_memory_.end()) {
                    it->endpoint_id = target_short;
                } else {
                    route_memory_.push_back(RouteMemoryEntry{ identity_key, cmd.flow, target_short });
                }
            }
            ReleaseSRWLockExclusive(&route_mem_lock_);
        }

        EmitCommandResult(res);

        if (FAILED(final_hr) && detail::IsAudioServiceFault(final_hr)) {
            ScheduleRecovery(final_hr);
        } else if (SUCCEEDED(final_hr)) {
            DisarmTimer(coalesce_timer_.Get());
            coalesce_armed_ = false;
            pending_dirty_  = 0u;
            PerformRebuild(false, false);
        }
    }

    void HandleResetAllAppRoutes(uint64_t cmd_id, const AudioCommand& cmd) noexcept {
        std::vector<uint32_t> active_pids;
        SnapshotPtr snap = LatestSnapshot();
        if (snap) {
            active_pids.reserve(snap->apps.size());
            for (const auto& app : snap->apps) {
                if (!app.is_system_sounds && app.pid != 0u) {
                    active_pids.push_back(app.pid);
                }
            }
        }

        const HRESULT hr = app_policy_.ResetAllPersistedEndpoints(active_pids.data(), active_pids.size());

        if (cmd.bool_flag_a && hr == S_OK) { // Preserve saved routes on failed or partial resets
            AcquireSRWLockExclusive(&route_mem_lock_);
            route_memory_.clear();
            ReleaseSRWLockExclusive(&route_mem_lock_);
            applied_routes_.clear();
        }

        CommandResult res{};
        res.kind         = cmd.kind;
        res.cmd_id       = cmd_id;
        res.drag_version = cmd.drag_version;
        res.status       = hr == S_FALSE ? Status::PartialOrUnsaved : detail::StatusFromHResult(hr);
        res.hresult      = static_cast<int32_t>(hr);
        EmitCommandResult(res);

        if (FAILED(hr) && detail::IsAudioServiceFault(hr)) {
            ScheduleRecovery(hr);
        } else {
            DisarmTimer(coalesce_timer_.Get());
            coalesce_armed_ = false;
            pending_dirty_  = 0u;
            PerformRebuild(false, false);
        }
    }

    void HandleSetDefaultDevice(uint64_t cmd_id, const AudioCommand& cmd) noexcept {
        const HRESULT hr = sys_policy_.SetDefaultDeviceAtomic(
            topology_.Enumerator(),
            cmd.endpoint_id,
            cmd.flow,
            cmd.bool_flag_a);

        CommandResult res{};
        res.kind         = cmd.kind;
        res.cmd_id       = cmd_id;
        res.drag_version = cmd.drag_version;
        res.status       = detail::StatusFromHResult(hr);
        res.hresult      = static_cast<int32_t>(hr);
        EmitCommandResult(res);

        if (FAILED(hr) && detail::IsAudioServiceFault(hr)) {
            ScheduleRecovery(hr);
        } else if (SUCCEEDED(hr)) {
            DisarmTimer(coalesce_timer_.Get());
            coalesce_armed_ = false;
            pending_dirty_  = 0u;
            PerformRebuild(false, false);
        }
    }

    void HandleSetGlobalMicMute(uint64_t cmd_id, const AudioCommand& cmd) noexcept {
        bool all_muted = false;
        const HRESULT hr = topology_.SetGlobalMicMute(cmd.mute_op, all_muted);

        CommandResult res{};
        res.kind         = cmd.kind;
        res.cmd_id       = cmd_id;
        res.drag_version = cmd.drag_version;
        res.status       = detail::StatusFromHResult(hr);
        res.hresult      = static_cast<int32_t>(hr);
        res.actual_muted = all_muted;
        EmitCommandResult(res);

        if (FAILED(hr) && detail::IsAudioServiceFault(hr)) {
            ScheduleRecovery(hr);
        } else if (SUCCEEDED(hr)) {
            DisarmTimer(coalesce_timer_.Get());
            coalesce_armed_ = false;
            pending_dirty_  = 0u;
            PerformRebuild(false, false);
        }
    }

    const AppAudioInfo* PickTargetAppForWheel(const AudioSnapshot& snap, uint32_t preferred_pid) const noexcept {
        // 1. Exact foreground PID (or sibling of foreground PID) with render session
        if (preferred_pid != 0u) {
            for (const auto& app : snap.apps) {
                if (app.is_system_sounds || !app.has_render_session) {
                    continue;
                }
                if (app.pid == preferred_pid) {
                    return &app;
                }
                for (uint32_t sib : app.sibling_pids) {
                    if (sib == preferred_pid) {
                        return &app;
                    }
                }
            }
        }

        // 2. Active render app with highest current peak
        const AppAudioInfo* best_active = nullptr;
        float best_peak = -1.0f;
        for (const auto& app : snap.apps) {
            if (app.is_system_sounds || !app.has_active_render) {
                continue;
            }
            const float pk = ReadPeak(snap.generation, app.peak_slot);
            if (!best_active || pk > best_peak) {
                best_active = &app;
                best_peak   = pk;
            }
        }
        if (best_active) {
            return best_active;
        }

        // 3. Any non-system app with a render session
        for (const auto& app : snap.apps) {
            if (!app.is_system_sounds && app.has_render_session) {
                return &app;
            }
        }
        return nullptr;
    }

    void HandleTrayWheelStep(uint64_t cmd_id, const AudioCommand& cmd) noexcept {
        CommandResult res{};
        res.kind         = cmd.kind;
        res.cmd_id       = cmd_id;
        res.drag_version = cmd.drag_version;

        if (cmd.int_param == 0) {
            res.status = Status::Ok;
            EmitCommandResult(res);
            return;
        }

        SnapshotPtr snap = LatestSnapshot();
        if (!snap) {
            res.status = Status::Internal;
            EmitCommandResult(res);
            return;
        }

        const bool alt   = (cmd.uint_param & kWheelModAlt) != 0u;
        const bool shift = (cmd.uint_param & kWheelModShift) != 0u;
        const int  dir   = (cmd.int_param > 0) ? 1 : -1;

        float vol_delta = 0.0f;
        if (cmd.scalar > 0.0f) {
            vol_delta = ClampUnit(cmd.scalar) * static_cast<float>(dir);
        } else {
            const int abs_param = (cmd.int_param < 0) ? -cmd.int_param : cmd.int_param;
            if (abs_param >= 60) {
                const int notches = std::max(1, abs_param / 120);
                vol_delta = static_cast<float>(notches) * 0.04f * static_cast<float>(dir);
            } else {
                vol_delta = static_cast<float>(std::clamp(abs_param, 1, 50)) * 0.01f * static_cast<float>(dir);
            }
        }

        const uint32_t pref_pid = (cmd.pid != 0u) ? cmd.pid : foreground_pid_.load(std::memory_order_relaxed);

        const uint64_t now_ms = GetTickCount64();
        auto latest_slot_scalar = [&](bool is_ep, DataFlow flow, uint32_t pid, std::wstring_view ep_id, float snap_val) noexcept -> float {
            const uint64_t hash = is_ep ? HashWideInsensitive(ep_id.data()) : 0u;
            for (const auto& s : vol_slots_) {
                if (s.is_endpoint != is_ep || s.flow != flow) continue;
                const bool match = is_ep
                    ? (s.endpoint_hash == hash && detail::WideEqualsInsensitive(s.endpoint_id, ep_id))
                    : (s.pid == pid);
                if (!match) continue;
                if (s.has_pending && s.pending_scalar >= 0.0f) {
                    return s.pending_scalar;
                }
                if (s.last_target_scalar >= 0.0f && (now_ms - s.last_write_tick_ms) <= 500u) {
                    return s.last_target_scalar;
                }
                break;
            }
            return snap_val;
        };

        if (!alt && !shift) {
            // Bucket 1 (Plain): foreground / active app render volume
            const AppAudioInfo* app = PickTargetAppForWheel(*snap, pref_pid);
            if (!app) {
                res.status  = Status::DeviceNotFound;
                res.hresult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                EmitCommandResult(res);
                return;
            }
            const float base_vol = latest_slot_scalar(false, DataFlow::Render, app->pid, {}, app->render_volume);
            AudioCommand vcmd{};
            vcmd.kind         = CommandKind::SetAppVolume;
            vcmd.flow         = DataFlow::Render;
            vcmd.pid          = app->pid;
            vcmd.scalar       = ClampUnit(base_vol + vol_delta);
            vcmd.mute_op      = MuteOp::Unchanged;
            vcmd.drag_version = cmd.drag_version;
            HandleVolumeCommand(cmd_id, vcmd);
            return;
        }

        if (!alt && shift) {
            // Bucket 2 (Shift): default render endpoint volume
            const EndpointInfo* def_ep = nullptr;
            for (const auto& ep : snap->render_endpoints) {
                if (detail::WideEqualsInsensitive(ep.id, snap->default_render_id)) {
                    def_ep = &ep;
                    break;
                }
            }
            if (!def_ep && !snap->render_endpoints.empty()) {
                def_ep = &snap->render_endpoints[0];
            }
            if (!def_ep) {
                res.status  = Status::DeviceNotFound;
                res.hresult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                EmitCommandResult(res);
                return;
            }
            const float base_vol = latest_slot_scalar(true, DataFlow::Render, 0u, def_ep->id, def_ep->volume_scalar);
            AudioCommand vcmd{};
            vcmd.kind         = CommandKind::SetEndpointVolume;
            vcmd.flow         = DataFlow::Render;
            vcmd.endpoint_id  = def_ep->id;
            vcmd.scalar       = ClampUnit(base_vol + vol_delta);
            vcmd.mute_op      = MuteOp::Unchanged;
            vcmd.drag_version = cmd.drag_version;
            HandleVolumeCommand(cmd_id, vcmd);
            return;
        }

        // Buckets 3 & 4 require active render endpoints to cycle
        if (snap->render_endpoints.empty()) {
            res.status  = Status::DeviceNotFound;
            res.hresult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            EmitCommandResult(res);
            return;
        }

        const size_t n = snap->render_endpoints.size();
        auto find_ep_index = [&](std::wstring_view id) noexcept -> size_t {
            for (size_t i = 0; i < n; ++i) {
                if (detail::WideEqualsInsensitive(snap->render_endpoints[i].id, id)) {
                    return i;
                }
            }
            return 0u;
        };

        if (alt && !shift) {
            // Bucket 3 (Alt): cycle foreground / active app output endpoint
            const AppAudioInfo* app = PickTargetAppForWheel(*snap, pref_pid);
            if (!app) {
                res.status  = Status::DeviceNotFound;
                res.hresult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                EmitCommandResult(res);
                return;
            }
            const std::wstring_view cur_id = app->routed_render_id.empty()
                                                 ? std::wstring_view(snap->default_render_id)
                                                 : std::wstring_view(app->routed_render_id);
            const size_t cur_idx  = find_ep_index(cur_id);
            const size_t next_idx = (dir > 0) ? ((cur_idx + 1u) % n) : ((cur_idx + n - 1u) % n);

            AudioCommand rcmd{};
            rcmd.kind             = CommandKind::SetAppRoute;
            rcmd.flow             = DataFlow::Render;
            rcmd.pid              = app->pid;
            rcmd.endpoint_id      = snap->render_endpoints[next_idx].id;
            rcmd.app_identity_key = app->app_identity_key;
            rcmd.bool_flag_a      = true;            // propagate siblings
            rcmd.bool_flag_b      = cmd.bool_flag_b; // optional remember
            rcmd.drag_version     = cmd.drag_version;
            HandleSetAppRoute(cmd_id, rcmd);
            return;
        }

        // Bucket 4 (Alt+Shift): cycle system default render endpoint
        const size_t cur_idx  = find_ep_index(snap->default_render_id);
        const size_t next_idx = (dir > 0) ? ((cur_idx + 1u) % n) : ((cur_idx + n - 1u) % n);

        AudioCommand dcmd{};
        dcmd.kind         = CommandKind::SetDefaultDevice;
        dcmd.flow         = DataFlow::Render;
        dcmd.endpoint_id  = snap->render_endpoints[next_idx].id;
        dcmd.bool_flag_a  = cmd.bool_flag_a; // include_comms
        dcmd.drag_version = cmd.drag_version;
        HandleSetDefaultDevice(cmd_id, dcmd);
    }

    void DrainCommands() noexcept {
        std::vector<QueuedCommand> batch;
        {
            AcquireSRWLockExclusive(&queue_lock_);
            if (!cmd_queue_.empty()) {
                batch.swap(cmd_queue_);
            }
            ReleaseSRWLockExclusive(&queue_lock_);
        }

        for (const auto& item : batch) {
            const AudioCommand& cmd = item.cmd;
            switch (cmd.kind) {
                case CommandKind::SetAppRoute:
                    HandleSetAppRoute(item.cmd_id, cmd);
                    break;

                case CommandKind::ResetAllAppRoutes:
                    HandleResetAllAppRoutes(item.cmd_id, cmd);
                    break;

                case CommandKind::SetDefaultDevice:
                    HandleSetDefaultDevice(item.cmd_id, cmd);
                    break;

                case CommandKind::SetAppVolume:
                case CommandKind::SetEndpointVolume:
                    HandleVolumeCommand(item.cmd_id, cmd);
                    break;

                case CommandKind::SetGlobalMicMute:
                    HandleSetGlobalMicMute(item.cmd_id, cmd);
                    break;

                case CommandKind::SetMeteringActive: {
                    metering_active_ = cmd.bool_flag_a;
                    if (cmd.uint_param > 0u) {
                        meter_interval_ms_ = std::clamp(cmd.uint_param, kMinMeterMs, kMaxMeterMs);
                    }
                    ReconcileWatchMode();
                    UpdateMeterTimerGate();
                    break;
                }

                case CommandKind::SetEndpointWatchActive: {
                    endpoint_watch_active_ = cmd.bool_flag_a;
                    ReconcileWatchMode();
                    break;
                }

                case CommandKind::SetForegroundPid: {
                    foreground_pid_.store(cmd.pid, std::memory_order_relaxed);
                    break;
                }

                case CommandKind::NotifyPowerResume: {
                    topology_.InvalidateProcessCache();
                    app_policy_.Reset();
                    sys_policy_.Reset();
                    recovery_attempt_ = 0u;
#if SR_INTERNAL_HAS_RT_MIRROR
                    if (rt::MirrorEngine* me = mirror_engine_ptr_.load(std::memory_order_acquire)) {
                        me->NotifyPowerResume();
                    }
#endif
                    DisarmTimer(coalesce_timer_.Get());
                    coalesce_armed_ = false;
                    pending_dirty_  = 0u;
                    PerformRebuild(true, true);
                    break;
                }

                case CommandKind::RefreshNow: {
                    recovery_attempt_ = 0u;
                    DisarmTimer(coalesce_timer_.Get());
                    coalesce_armed_ = false;
                    pending_dirty_  = 0u;
                    PerformRebuild(false, true);
                    break;
                }

                case CommandKind::TrayWheelStep:
                    HandleTrayWheelStep(item.cmd_id, cmd);
                    break;

                case CommandKind::None:
                default:
                    break;
            }
        }
    }

    void SampleMetersTick() noexcept {
        meter_timer_armed_ = false;

        if (!metering_active_ || (topology_.ActiveMeterableCount() == 0u && ActiveMirrorCount() == 0u)) {
            UpdateMeterTimerGate();
            return;
        }

        bool has_signal = false;
        const HRESULT hr = topology_.SamplePeaks(peaks_, kMaxPeakSlots, has_signal);
        has_active_peak_signal_.store(has_signal, std::memory_order_relaxed);

        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED) {
            QueueTopologyRefresh(topology::DirtyBits::Devices);
            return;
        }
        if (FAILED(hr)) {
            ScheduleRecovery(hr);
            return;
        }

        EmitEvent(static_cast<uint32_t>(EventMask::PeaksUpdated), CurrentGeneration(), 0);

        // Re-arm one-shot timer ONLY while metering remains active and meterable sources exist
        if (metering_active_ && (topology_.ActiveMeterableCount() > 0u || ActiveMirrorCount() > 0u)) {
            ArmOneShotTimer(meter_timer_.Get(), meter_interval_ms_);
            meter_timer_armed_ = true;
        }
    }

    void WorkerMain() noexcept {
        detail::RoInitGuard   ro_guard;
        detail::MtaUsageGuard mta_guard;

        const HRESULT hr_ro = ro_guard.Init(detail::RoInitMode::MultiThreaded);
        if (FAILED(hr_ro) && hr_ro != RPC_E_CHANGED_MODE) {
            init_status_ = Status::ComFailure;
            SetEvent(init_done_event_.Get());
            return;
        }
        (void)mta_guard.Acquire();

        const HRESULT hr_topo = topology_.Initialize(wake_event_.Get(), config_.include_system_sounds);
        if (SUCCEEDED(hr_topo)) {
            PerformRebuild(false, true);
            init_status_ = Status::Ok;
        } else {
            // Engine still starts cleanly if AudioSrv is momentarily unavailable and schedules recovery
            init_status_ = Status::Ok;
            ScheduleRecovery(hr_topo);
        }

        SetEvent(init_done_event_.Get());

        HANDLE wait_handles[6] = {
            stop_event_.Get(),
            wake_event_.Get(),
            coalesce_timer_.Get(),
            meter_timer_.Get(),
            vol_coalesce_timer_.Get(),
            recovery_timer_.Get(),
        };

        for (;;) {
            const DWORD w = WaitForMultipleObjectsEx(6u, wait_handles, FALSE, INFINITE, FALSE);
            if (w == WAIT_OBJECT_0 || w == WAIT_FAILED) {
                if (w == WAIT_OBJECT_0 && drain_on_stop_) {
                    DrainCommands();
                    for (auto& slot : vol_slots_) {
                        if (slot.has_pending) {
                            ExecuteVolumeWrite(slot, slot.pending_cmd_id, slot.pending_drag_version,
                                               slot.pending_scalar, slot.pending_mute_op, GetTickCount64());
                        }
                    }
                }
                break; // Stop signaled
            }

            if (w == WAIT_OBJECT_0 + 1u) {
                // 1. Drain async commands immediately
                DrainCommands();

                // 2. Check if route memory was freshly loaded from host
                if (route_memory_loaded_flag_.exchange(false, std::memory_order_acq_rel)) {
                    applied_routes_.clear();
                    DisarmTimer(coalesce_timer_.Get());
                    coalesce_armed_ = false;
                    pending_dirty_  = 0u;
                    PerformRebuild(false, true);
                }

                // 3. Check if mirror count changed
                if (mirror_state_dirty_.exchange(false, std::memory_order_acq_rel)) {
                    PerformRebuild(false, false);
                }

                // 4. Coalesce incoming WASAPI notification bursts (35 ms one-shot window)
                const uint32_t dirty = topology_.ConsumeDirtyFlags();
                if (dirty != topology::DirtyBits::None) {
                    if ((dirty & topology::DirtyBits::NeedsRecovery) != 0u) {
                        ScheduleRecovery(AUDCLNT_E_SERVICE_NOT_RUNNING);
                    } else {
                        QueueTopologyRefresh(dirty);
                    }
                }
            } else if (w == WAIT_OBJECT_0 + 2u) {
                // 35 ms burst coalescer fired -> dispatch cheapest valid refresh path
                coalesce_armed_ = false;
                const uint32_t dirty = pending_dirty_ | topology_.ConsumeDirtyFlags();
                pending_dirty_ = 0u;

                if ((dirty & topology::DirtyBits::NeedsRecovery) != 0u) {
                    ScheduleRecovery(AUDCLNT_E_SERVICE_NOT_RUNNING);
                } else if (dirty == topology::DirtyBits::Volumes) {
                    if (!PerformVolumesFastRefresh()) {
                        PerformRebuild(false, false);
                    }
                } else if ((dirty & (topology::DirtyBits::Devices |
                                     topology::DirtyBits::DefaultDevice |
                                     topology::DirtyBits::DeviceActivated)) == 0u &&
                           (dirty & topology::DirtyBits::Sessions) != 0u) {
                    if (!PerformSessionsFastRebuild((dirty & topology::DirtyBits::Volumes) != 0u, true)) {
                        PerformRebuild(false, true);
                    }
                } else {
                    const bool dev_activated = (dirty & topology::DirtyBits::DeviceActivated) != 0u;
                    const bool check_routes  = dev_activated || ((dirty & topology::DirtyBits::Sessions) != 0u);
                    PerformRebuild(dev_activated, check_routes);
                }
            } else if (w == WAIT_OBJECT_0 + 3u) {
                // Gated peak meter timer fired
                SampleMetersTick();
            } else if (w == WAIT_OBJECT_0 + 4u) {
                // 60 ms trailing volume coalescer fired
                FlushVolumeCoalescer();
            } else if (w == WAIT_OBJECT_0 + 5u) {
                // Audio service recovery retry timer fired
                RunRecoveryAttempt();
            }
        }

        // Clean teardown inside the MTA worker thread before RoUninitialize
        DisarmTimer(coalesce_timer_.Get());
        DisarmTimer(meter_timer_.Get());
        DisarmTimer(vol_coalesce_timer_.Get());
        DisarmTimer(recovery_timer_.Get());

        topology_.Shutdown();
        app_policy_.Reset();
        sys_policy_.Reset();
    }

    // Configuration & immutable callbacks
    EngineConfig config_{};
    std::atomic<bool> drain_on_stop_{false};
    Status       init_status_ = Status::Ok;

    // Synchronization primitives (control plane ONLY — never touched by RT audio threads)
    mutable SRWLOCK snapshot_lock_{};
    SnapshotPtr     snapshot_;

    SRWLOCK                    queue_lock_{};
    std::vector<QueuedCommand> cmd_queue_;
    std::atomic<uint64_t>      next_cmd_id_{1u};

    mutable SRWLOCK               route_mem_lock_{};
    std::vector<RouteMemoryEntry> route_memory_;
    std::atomic<bool>             route_memory_loaded_flag_{false};

    mutable SRWLOCK mirror_lock_{};
#if SR_INTERNAL_HAS_RT_MIRROR
    std::unique_ptr<rt::MirrorEngine> mirror_engine_;
    std::atomic<rt::MirrorEngine*>    mirror_engine_ptr_{nullptr};
#endif
    std::vector<ActiveMirrorRecord>   active_mirrors_;
    std::atomic<bool>                 mirror_state_dirty_{false};

    // Channel B: Pure lock-free hot peak storage
    alignas(64) std::atomic<float>    peaks_[kMaxPeakSlots]{};
    alignas(64) std::atomic<uint64_t> peak_generation_{0u};
    std::atomic<uint32_t>             peak_slot_count_{0u};
    std::atomic<bool>                 has_active_peak_signal_{false};
    std::atomic<uint32_t>             foreground_pid_{0u};

    // Worker thread & waitable handles
    detail::HandleGuard worker_thread_;
    detail::HandleGuard stop_event_;
    detail::HandleGuard wake_event_;
    detail::HandleGuard init_done_event_;
    detail::HandleGuard coalesce_timer_;
    detail::HandleGuard meter_timer_;
    detail::HandleGuard vol_coalesce_timer_;
    detail::HandleGuard recovery_timer_;

    // Worker-thread-private state (zero locks needed)
    topology::AudioTopology   topology_;
    policy::AudioPolicyConfig app_policy_;
    policy::PolicyConfig      sys_policy_;

    uint64_t next_generation_       = 1u;
    uint32_t pending_dirty_         = 0u;
    uint32_t meter_interval_ms_     = kDefaultMeterMs;
    uint32_t recovery_attempt_      = 0u;
    bool     metering_active_       = false;
    bool     endpoint_watch_active_ = false;
    bool     coalesce_armed_        = false;
    bool     meter_timer_armed_     = false;
    bool     vol_timer_armed_       = false;
    bool     recovery_timer_armed_  = false;
    bool     service_disconnected_  = false;

    std::vector<VolumeTargetSlot>   vol_slots_;
    std::vector<AppliedRouteRecord> applied_routes_;
};

// ==================== AudioEngine Public API ====================

AudioEngine::AudioEngine(Impl* impl) noexcept : impl_(impl) {}

AudioEngine::~AudioEngine() noexcept {
    delete impl_;
    impl_ = nullptr;
}

Status AudioEngine::Create(const EngineConfig& config, std::unique_ptr<AudioEngine>& out_engine) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    out_engine.reset();

    EngineConfig sanitized = config;
    if (sanitized.sync_cluster_ms > 80u) {
        sanitized.sync_cluster_ms = 80u;
    }

    Impl* impl = new (std::nothrow) Impl(sanitized);
    if (!impl) {
        return Status::Internal;
    }

    const Status st = impl->StartWorker();
    if (st != Status::Ok) {
        delete impl;
        return st;
    }

    std::unique_ptr<AudioEngine> engine(new (std::nothrow) AudioEngine(impl));
    if (!engine) {
        delete impl;
        return Status::Internal;
    }

    out_engine = std::move(engine);
    return Status::Ok;
}

SnapshotPtr AudioEngine::LatestSnapshot() const noexcept {
    return impl_ ? impl_->LatestSnapshot() : SnapshotPtr{};
}

float AudioEngine::ReadPeak(uint64_t expected_generation, uint32_t peak_slot) const noexcept {
    return impl_ ? impl_->ReadPeak(expected_generation, peak_slot) : 0.0f;
}

uint32_t AudioEngine::ReadPeaksBatch(uint64_t expected_generation, float* out_peaks, uint32_t cap) const noexcept {
    return impl_ ? impl_->ReadPeaksBatch(expected_generation, out_peaks, cap) : 0u;
}

bool AudioEngine::HasActivePeakSignal() const noexcept {
    return impl_ ? impl_->HasActivePeakSignal() : false;
}

uint64_t AudioEngine::PostCommand(const AudioCommand& cmd) noexcept {
    return impl_ ? impl_->PostCommand(cmd) : 0u;
}

void AudioEngine::DrainAndStop() noexcept {
    if (impl_) impl_->DrainAndStop();
}

uint64_t AudioEngine::SetMeteringActive(bool active, uint32_t interval_ms) noexcept {
    AudioCommand cmd{};
    cmd.kind        = CommandKind::SetMeteringActive;
    cmd.bool_flag_a = active;
    cmd.uint_param  = interval_ms;
    return PostCommand(cmd);
}

uint64_t AudioEngine::SetEndpointWatchActive(bool active) noexcept {
    AudioCommand cmd{};
    cmd.kind        = CommandKind::SetEndpointWatchActive;
    cmd.bool_flag_a = active;
    return PostCommand(cmd);
}

uint64_t AudioEngine::SetForegroundPid(uint32_t pid) noexcept {
    if (!impl_) {
        return 0u;
    }
    impl_->foreground_pid_.store(pid, std::memory_order_relaxed);
    return impl_->next_cmd_id_.fetch_add(1u, std::memory_order_relaxed);
}

uint64_t AudioEngine::NotifyPowerResume() noexcept {
    AudioCommand cmd{};
    cmd.kind = CommandKind::NotifyPowerResume;
    return PostCommand(cmd);
}

uint64_t AudioEngine::RequestRefresh() noexcept {
    AudioCommand cmd{};
    cmd.kind = CommandKind::RefreshNow;
    return PostCommand(cmd);
}

void AudioEngine::LoadRouteMemory(const RouteMemoryEntry* entries, size_t count) noexcept {
    if (impl_) {
        impl_->LoadRouteMemory(entries, count);
    }
}

void AudioEngine::ExportRouteMemory(std::vector<RouteMemoryEntry>& out) const noexcept {
    if (impl_) {
        impl_->ExportRouteMemory(out);
    } else {
        out.clear();
    }
}

Status AudioEngine::StartMirror(const MirrorSpec& spec, uint64_t& out_mirror_id) noexcept {
    out_mirror_id = 0u;
    return impl_ ? impl_->StartMirror(spec, out_mirror_id) : Status::InvalidArg;
}

Status AudioEngine::UpdateMirrorGain(uint64_t mirror_id, float gain, bool muted) noexcept {
    return impl_ ? impl_->UpdateMirrorGain(mirror_id, gain, muted) : Status::InvalidArg;
}

Status AudioEngine::GetMirrorStats(uint64_t mirror_id, MirrorStats& out_stats) const noexcept {
    out_stats = MirrorStats{};
    return impl_ ? impl_->GetMirrorStats(mirror_id, out_stats) : Status::InvalidArg;
}

void AudioEngine::StopMirror(uint64_t mirror_id) noexcept {
    if (impl_) {
        impl_->StopMirror(mirror_id);
    }
}

uint32_t AudioEngine::ActiveMirrorCount() const noexcept {
    return impl_ ? impl_->ActiveMirrorCount() : 0u;
}

uint32_t AudioEngine::QueryFeatureFlags() noexcept {
    uint32_t flags = 0u;
    const dsp::DspCaps caps = dsp::QueryDspCaps();
    if (caps.has_avx2) {
        flags |= SR_FEAT_AVX2;
    }
    if (caps.has_neon) {
        flags |= SR_FEAT_ARM64_NEON;
    }
#if SR_INTERNAL_HAS_RT_MIRROR
    flags |= SR_FEAT_RT_MIRROR;
    if (rt::MirrorEngine::IsProcessLoopbackSupported()) {
        flags |= SR_FEAT_PROCESS_LOOPBACK;
    }
#else
    if (detail::QueryOsBuildNumber() >= 20348u) {
        flags |= SR_FEAT_PROCESS_LOOPBACK;
    }
#endif
    return flags;
}

uint32_t AudioEngine::QueryOsBuildNumber() noexcept {
    return detail::QueryOsBuildNumber();
}

} // namespace sr::audio
