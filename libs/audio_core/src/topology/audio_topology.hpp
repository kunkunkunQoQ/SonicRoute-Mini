#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>

#include "internal/com_ptr.hpp"
#include "policy/audio_policy_config.hpp"
#include "sr_audio/types.hpp"
#include "topology/process_identity.hpp"

namespace sr::audio::topology {

namespace DirtyBits {
inline constexpr uint32_t None            = 0u;
inline constexpr uint32_t Devices         = 1u << 0;
inline constexpr uint32_t DefaultDevice   = 1u << 1;
inline constexpr uint32_t DeviceActivated = 1u << 2;
inline constexpr uint32_t Sessions        = 1u << 3;
inline constexpr uint32_t Volumes         = 1u << 4;
inline constexpr uint32_t NeedsRecovery   = 1u << 5;
} // namespace DirtyBits

enum class WatchMode : uint8_t {
    None            = 0, // Only IMMNotificationClient (0 per-endpoint watches)
    SessionCreation = 1, // + IAudioSessionNotification (for idle route-memory auto-apply)
    Full            = 2, // + IAudioEndpointVolumeCallback + IAudioSessionEvents
};

struct EndpointChanges {
    std::vector<std::wstring> invalidated;
    std::vector<std::wstring> arrived;
};

// Remember removals even if the same endpoint returns within one coalescing
// window. COM callbacks never allocate, call into WASAPI or wait on the worker.
class EndpointTransitions {
public:
    void Removed(const wchar_t* id) noexcept;
    EndpointChanges Collect(const AudioSnapshot& previous, const AudioSnapshot& current) noexcept;
private:
    static constexpr size_t kMaxRemoved = 32;
    std::atomic<uint64_t> removed_[kMaxRemoved]{};
    std::atomic<bool> overflow_{false};
};

// Shared refcounted signal state so late COM RPC callbacks can never UAF AudioTopology
struct TopologySignalHub {
    std::atomic<uint32_t> ref_count{1u};
    std::atomic<uint32_t> dirty_flags{0u};
    std::atomic<bool>     alive{true};
    HANDLE                wake_event = nullptr;
    EndpointTransitions   transitions;

    void AddRef() noexcept {
        ref_count.fetch_add(1u, std::memory_order_relaxed);
    }
    void Release() noexcept {
        if (ref_count.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
            if (wake_event) {
                CloseHandle(wake_event);
                wake_event = nullptr;
            }
            delete this;
        }
    }

    void Signal(uint32_t bits) noexcept {
        if (!alive.load(std::memory_order_acquire)) {
            return;
        }
        dirty_flags.fetch_or(bits, std::memory_order_release);
        if (wake_event) {
            SetEvent(wake_event);
        }
    }
};

// Manages Core Audio device enumeration, session aggregation, COM notifications,
// volume/mute writes, peak metering bindings, and audio-service recovery.
// Owned exclusively by the dedicated MTA worker thread.
class AudioTopology {
public:
    AudioTopology() noexcept = default;
    ~AudioTopology() noexcept;

    AudioTopology(const AudioTopology&) = delete;
    AudioTopology& operator=(const AudioTopology&) = delete;

    HRESULT Initialize(HANDLE engine_wake_event, bool include_system_sounds) noexcept;
    void    Shutdown() noexcept;
    HRESULT Recover() noexcept;

    void SetWatchMode(WatchMode mode) noexcept;
    void SetMeteringEnabled(bool enabled) noexcept;
    void SetMirrorSources(std::vector<uint32_t> pids) noexcept { mirror_sources_ = std::move(pids); }
    [[nodiscard]] WatchMode CurrentWatchMode() const noexcept { return watch_mode_; }
    [[nodiscard]] bool      IsMeteringEnabled() const noexcept { return metering_enabled_; }

    uint32_t ConsumeDirtyFlags() noexcept;

    // Enumerates endpoints & sessions, queries persisted routes, assigns peak slots,
    // and reconciles COM watches.
    HRESULT RebuildSnapshot(
        AudioSnapshot&             out_snapshot,
        policy::AudioPolicyConfig& app_policy) noexcept;

    // Fast path for DirtyBits::Volumes: refreshes endpoint & session volume/mute from cached
    // COM interfaces without tearing down watches or re-enumerating devices/processes.
    HRESULT RefreshVolumesFast(AudioSnapshot& in_out_snapshot) noexcept;

    // Fast path for DirtyBits::Sessions (no endpoint/default changes): preserves existing
    // endpoint controls, endpoint watches, and endpoint meters; re-enumerates sessions only.
    HRESULT RebuildSessionsFast(
        const AudioSnapshot&       previous,
        AudioSnapshot&             out_snapshot,
        policy::AudioPolicyConfig& app_policy,
        bool                       refresh_endpoint_volumes) noexcept;

    EndpointChanges CollectChanges(const AudioSnapshot& previous, const AudioSnapshot& current) noexcept {
        return signal_hub_ ? signal_hub_->transitions.Collect(previous, current) : EndpointChanges{};
    }

    // Direct mixer writes (all stamp kSonicRouteEventContextGuid to break echo loops)
    HRESULT SetEndpointVolume(
        std::wstring_view endpoint_id,
        DataFlow          flow,
        float             scalar,
        MuteOp            mute_op,
        float&            out_actual_scalar,
        bool&             out_actual_muted) noexcept;

    HRESULT SetAppVolume(
        uint32_t pid,
        DataFlow flow,
        float    scalar,
        MuteOp   mute_op,
        float&   out_actual_scalar,
        bool&    out_actual_muted) noexcept;

    HRESULT SetGlobalMicMute(MuteOp mute_op, bool& out_all_muted) noexcept;

    // Samples bound IAudioMeterInformation objects directly into lock-free atomic peak array.
    // Preserve device invalidation separately from a service-wide disconnect.
    HRESULT SamplePeaks(std::atomic<float>* peaks_out, uint32_t max_slots, bool& out_has_signal) noexcept;

    void InvalidateProcessCache() noexcept { process_resolver_.ClearCaches(); }

    [[nodiscard]] IMMDeviceEnumerator* Enumerator() const noexcept { return enumerator_.Get(); }
    [[nodiscard]] uint32_t             ActiveMeterableCount() const noexcept { return active_meterable_count_; }

private:
    struct EndpointControlEntry {
        uint64_t                             endpoint_hash = 0;
        DataFlow                             flow          = DataFlow::Render;
        std::wstring                         id;
        detail::ComPtr<IAudioEndpointVolume> volume;
        detail::ComPtr<IAudioSessionManager2> session_mgr;
        detail::ComPtr<IAudioEndpointVolumeCallback> vol_cb;
        detail::ComPtr<IAudioSessionNotification>    session_cb;
        bool                                 vol_cb_registered     = false;
        bool                                 session_cb_registered = false;
    };

    struct SessionControlBinding {
        uint32_t                            pid              = 0;
        DataFlow                            flow             = DataFlow::Render;
        bool                                is_system_sounds = false;
        bool                                is_active        = false;
        detail::ComPtr<ISimpleAudioVolume>  simple_volume;
        detail::ComPtr<IAudioSessionControl> session_ctrl;
        detail::ComPtr<IAudioSessionEvents> events_cb;
        bool                                events_registered = false;
    };

    struct MeterSlotBinding {
        uint32_t                                          slot = 0;
        std::vector<detail::ComPtr<IAudioMeterInformation>> meters;
    };

    struct IndirectStrCacheEntry {
        uint64_t     hash = 0;
        std::wstring raw;
        std::wstring resolved;
        bool         ok = false;
    };

    struct PassPidCacheEntry {
        uint32_t             raw_pid = 0;
        ProcessResolveStatus status  = ProcessResolveStatus::DeadOrInvalid;
        ProcessInfo          info{};
    };

    void UnregisterAllWatches() noexcept;
    void UnregisterSessionEventWatches(bool keep_mirror_sources = false) noexcept;
    bool ResolveIndirectCached(std::wstring_view raw, std::wstring& out_resolved) noexcept;
    HRESULT EnumerateFlowEndpoints(
        DataFlow                   flow,
        std::vector<EndpointInfo>& out_endpoints,
        std::wstring&              out_default_id,
        uint32_t&                  next_peak_slot) noexcept;

    HRESULT EnumerateFlowSessions(
        DataFlow                                    flow,
        std::vector<AppAudioInfo>&                  apps,
        std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>>& app_meters,
        std::vector<PassPidCacheEntry>&             pass_pid_cache) noexcept;

    void FinalizeAppsSnapshot(
        AudioSnapshot&                              out_snapshot,
        std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>>& app_meters,
        uint32_t&                                   next_peak_slot,
        policy::AudioPolicyConfig&                  app_policy) noexcept;

    TopologySignalHub*                     signal_hub_            = nullptr;
    detail::ComPtr<IMMDeviceEnumerator>    enumerator_;
    detail::ComPtr<IMMNotificationClient>  device_notify_cb_;
    bool                                   device_notify_reg_     = false;
    bool                                   include_system_sounds_ = true;
    bool                                   metering_enabled_      = false;
    WatchMode                              watch_mode_            = WatchMode::None;
    uint32_t                               active_meterable_count_= 0u;
    size_t                                 endpoint_meter_count_  = 0u;
    uint32_t                               endpoint_peak_slots_   = 0u;

    ProcessIdentityResolver                process_resolver_;
    std::vector<IndirectStrCacheEntry>     indirect_str_cache_;
    std::vector<EndpointControlEntry>      endpoint_controls_;
    std::vector<SessionControlBinding>     session_controls_;
    std::vector<MeterSlotBinding>          meter_slots_;
    std::vector<uint32_t>                  mirror_sources_;
};

} // namespace sr::audio::topology
