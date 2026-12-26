#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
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

// Shared refcounted signal state so late COM RPC callbacks can never UAF AudioTopology
struct TopologySignalHub {
    std::atomic<uint32_t> ref_count{1u};
    std::atomic<uint32_t> dirty_flags{0u};
    std::atomic<bool>     alive{true};
    HANDLE                wake_event = nullptr;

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
    [[nodiscard]] WatchMode CurrentWatchMode() const noexcept { return watch_mode_; }

    uint32_t ConsumeDirtyFlags() noexcept;

    // Enumerates endpoints & sessions, queries persisted routes, assigns peak slots,
    // reconciles COM watches, and outputs any endpoints whose state/format changed.
    HRESULT RebuildSnapshot(
        AudioSnapshot&             out_snapshot,
        policy::AudioPolicyConfig& app_policy,
        std::vector<std::wstring>& out_changed_endpoint_ids) noexcept;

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
    // Returns false if an audio service fault was detected (caller should Recover()).
    bool SamplePeaks(std::atomic<float>* peaks_out, uint32_t max_slots, bool& out_has_signal) noexcept;

    void InvalidateProcessCache() noexcept { process_resolver_.ClearCaches(); }

    [[nodiscard]] IMMDeviceEnumerator* Enumerator() const noexcept { return enumerator_.Get(); }
    [[nodiscard]] uint32_t             ActiveMeterableCount() const noexcept { return active_meterable_count_; }

private:
    struct EndpointFormatSig {
        uint64_t     endpoint_hash   = 0;
        std::wstring id;
        uint32_t     sample_rate_hz  = 0;
        uint16_t     channels        = 0;
        uint16_t     bits_per_sample = 0;
    };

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
        detail::ComPtr<ISimpleAudioVolume>  simple_volume;
        detail::ComPtr<IAudioSessionControl> session_ctrl;
        detail::ComPtr<IAudioSessionEvents> events_cb;
        bool                                events_registered = false;
    };

    struct MeterSlotBinding {
        uint32_t                                          slot = 0;
        std::vector<detail::ComPtr<IAudioMeterInformation>> meters;
    };

    void UnregisterAllWatches() noexcept;
    void UnregisterSessionEventWatches() noexcept;
    HRESULT EnumerateFlowEndpoints(
        DataFlow                   flow,
        std::vector<EndpointInfo>& out_endpoints,
        std::wstring&              out_default_id,
        uint32_t&                  next_peak_slot) noexcept;

    HRESULT EnumerateFlowSessions(
        DataFlow                                    flow,
        std::vector<AppAudioInfo>&                  apps,
        std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>>& app_meters) noexcept;

    void DetectChangedEndpoints(
        const AudioSnapshot&       snapshot,
        std::vector<std::wstring>& out_changed_ids) noexcept;

    TopologySignalHub*                     signal_hub_            = nullptr;
    detail::ComPtr<IMMDeviceEnumerator>    enumerator_;
    detail::ComPtr<IMMNotificationClient>  device_notify_cb_;
    bool                                   device_notify_reg_     = false;
    bool                                   include_system_sounds_ = true;
    WatchMode                              watch_mode_            = WatchMode::None;
    uint32_t                               active_meterable_count_= 0u;

    ProcessIdentityResolver                process_resolver_;
    std::vector<EndpointControlEntry>      endpoint_controls_;
    std::vector<SessionControlBinding>     session_controls_;
    std::vector<MeterSlotBinding>          meter_slots_;
    std::vector<EndpointFormatSig>         prev_endpoint_sigs_;
};

} // namespace sr::audio::topology
