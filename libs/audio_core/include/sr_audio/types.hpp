#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "../sr_audio_capi.h"

namespace sr::audio {

inline constexpr uint32_t kMaxPeakSlots = SR_MAX_PEAK_SLOTS;

enum class DataFlow : uint8_t {
    Render  = 0,
    Capture = 1,
};

enum class DeviceRole : uint8_t {
    Console        = 0,
    Multimedia     = 1,
    Communications = 2,
};

enum class MuteOp : int8_t {
    Unchanged = -1,
    Unmute    = 0,
    Mute      = 1,
    Toggle    = 2,
};

enum class Status : int32_t {
    Ok               = SR_OK,
    PartialOrUnsaved = SR_S_PARTIAL_OR_UNSAVED,
    InvalidArg       = SR_ERR_INVALID_ARG,
    AbiMismatch      = SR_ERR_ABI_MISMATCH,
    BufferTooSmall   = SR_ERR_BUFFER_TOO_SMALL,
    NotSupported     = SR_ERR_NOT_SUPPORTED,
    NotRoutable      = SR_ERR_NOT_ROUTABLE,
    DeviceNotFound   = SR_ERR_DEVICE_NOT_FOUND,
    ComFailure       = SR_ERR_COM_FAILURE,
    Busy             = SR_ERR_BUSY,
    QueueFull        = SR_ERR_QUEUE_FULL,
    Internal         = SR_ERR_INTERNAL,
};

enum class DiagnosticFlags : uint32_t {
    None                     = SR_DIAG_NONE,
    DeviceInExclusiveUse     = SR_DIAG_DEVICE_IN_EXCLUSIVE_USE,
    ProtectedProcessFallback = SR_DIAG_PROTECTED_PROCESS_FALLBACK,
    LoopbackSilentOrDrm      = SR_DIAG_LOOPBACK_SILENT_OR_DRM,
    ShortPeriodDegraded      = SR_DIAG_SHORT_PERIOD_DEGRADED,
};

constexpr DiagnosticFlags operator|(DiagnosticFlags a, DiagnosticFlags b) noexcept {
    return static_cast<DiagnosticFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr DiagnosticFlags operator&(DiagnosticFlags a, DiagnosticFlags b) noexcept {
    return static_cast<DiagnosticFlags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr DiagnosticFlags& operator|=(DiagnosticFlags& a, DiagnosticFlags b) noexcept {
    a = a | b;
    return a;
}
constexpr bool HasFlag(DiagnosticFlags value, DiagnosticFlags flag) noexcept {
    return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0;
}

enum class EventMask : uint32_t {
    None               = 0u,
    SnapshotChanged    = SR_EVT_SNAPSHOT_CHANGED,
    PeaksUpdated       = SR_EVT_PEAKS_UPDATED,
    CommandCompleted   = SR_EVT_COMMAND_COMPLETED,
    MirrorState        = SR_EVT_MIRROR_STATE,
    DiagnosticsChanged = SR_EVT_DIAGNOSTICS_CHANGED,
    EngineFault        = SR_EVT_ENGINE_FAULT,
};

constexpr EventMask operator|(EventMask a, EventMask b) noexcept {
    return static_cast<EventMask>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr bool HasEvent(uint32_t mask, EventMask e) noexcept {
    return (mask & static_cast<uint32_t>(e)) != 0;
}

struct EndpointInfo {
    uint64_t        endpoint_hash          = 0;
    std::wstring    id;
    std::wstring    friendly_name;
    DataFlow        flow                   = DataFlow::Render;
    bool            is_default_console     = false;
    bool            is_default_multimedia  = false;
    bool            is_default_comms       = false;
    bool            available              = true;
    uint32_t        sample_rate_hz         = 0;
    uint16_t        channels               = 0;
    uint16_t        bits_per_sample        = 0;
    float           volume_scalar          = 1.0f;
    bool            muted                  = false;
    DiagnosticFlags diagnostics            = DiagnosticFlags::None;
    uint32_t        peak_slot              = kMaxPeakSlots;
};

struct AppAudioInfo {
    uint32_t              pid                = 0;
    uint64_t              process_create_ft  = 0;
    uint64_t              identity_hash      = 0;
    std::wstring          app_identity_key;   // "app:<AUMID>" or "exe:<FullPath>"
    std::wstring          process_name;       // Image stem without ".exe"
    std::wstring          display_name;       // Resolved human-friendly display name
    std::wstring          icon_path;          // Session icon path or full exe path
    bool                  is_system_sounds   = false;
    bool                  has_active_render  = false;
    bool                  has_active_capture = false;
    bool                  has_render_session = false;
    bool                  has_capture_session= false;

    std::wstring          routed_render_id;   // Empty == System Default
    std::wstring          routed_capture_id;  // Empty == System Default
    float                 render_volume      = 1.0f;
    bool                  render_muted       = false;
    float                 capture_volume     = 1.0f;
    bool                  capture_muted      = false;
    uint32_t              session_count      = 0;
    std::vector<uint32_t> sibling_pids;
    std::vector<std::wstring> mirror_sink_ids;
    std::vector<std::wstring> active_render_ids; // Actual active sessions, independent of saved policy.
    DiagnosticFlags       diagnostics        = DiagnosticFlags::None;
    uint32_t              peak_slot          = kMaxPeakSlots;
};

struct AudioSnapshot {
    uint64_t                  generation          = 0;
    uint64_t                  timestamp_qpc       = 0;
    std::wstring              default_render_id;
    std::wstring              default_capture_id;
    std::vector<EndpointInfo> render_endpoints;
    std::vector<EndpointInfo> capture_endpoints;
    std::vector<AppAudioInfo> apps;
    uint32_t                  total_peak_slots    = 0;
    uint32_t                  active_mirror_count = 0;
    uint32_t                  foreground_pid      = 0;
    bool                      all_mics_muted      = false;
    bool                      any_mic_present     = false;
    int32_t                   last_hr             = 0;

    mutable std::atomic<uint32_t> ref_count_{1};

    void AddRef() const noexcept {
        ref_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void Release() const noexcept {
        if (ref_count_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
};

// Lightweight intrusive pointer for zero-lock immutable snapshot passing
class SnapshotPtr {
public:
    SnapshotPtr() noexcept = default;
    explicit SnapshotPtr(const AudioSnapshot* p, bool add_ref = false) noexcept : ptr_(p) {
        if (ptr_ && add_ref) ptr_->AddRef();
    }
    SnapshotPtr(const SnapshotPtr& o) noexcept : ptr_(o.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    SnapshotPtr(SnapshotPtr&& o) noexcept : ptr_(std::exchange(o.ptr_, nullptr)) {}
    ~SnapshotPtr() noexcept { Reset(); }

    SnapshotPtr& operator=(const SnapshotPtr& o) noexcept {
        if (this != &o) {
            Reset();
            ptr_ = o.ptr_;
            if (ptr_) ptr_->AddRef();
        }
        return *this;
    }
    SnapshotPtr& operator=(SnapshotPtr&& o) noexcept {
        if (this != &o) {
            Reset();
            ptr_ = std::exchange(o.ptr_, nullptr);
        }
        return *this;
    }

    void Reset() noexcept {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

    const AudioSnapshot* Get() const noexcept { return ptr_; }
    const AudioSnapshot* operator->() const noexcept { return ptr_; }
    const AudioSnapshot& operator*() const noexcept { return *ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    const AudioSnapshot* ptr_ = nullptr;
};

enum class CommandKind : uint8_t {
    None = 0,
    SetAppRoute,
    ResetAllAppRoutes,
    SetDefaultDevice,
    SetAppVolume,
    SetEndpointVolume,
    SetGlobalMicMute,
    SetMeteringActive,
    SetEndpointWatchActive,
    SetForegroundPid,
    NotifyPowerResume,
    RefreshNow,
    TrayWheelStep,
};

// Flat tagged command struct (no std::variant bloat)
struct AudioCommand {
    CommandKind  kind               = CommandKind::None;
    DataFlow     flow               = DataFlow::Render;
    MuteOp       mute_op            = MuteOp::Unchanged;
    bool         bool_flag_a        = false; // propagate_siblings / include_comms / active / clear_saved
    bool         bool_flag_b        = false; // remember_route
    uint32_t     pid                = 0;
    uint64_t     process_create_ft  = 0;
    uint32_t     drag_version       = 0;
    uint32_t     uint_param         = 0;     // interval_ms / modifiers
    int32_t      int_param          = 0;     // wheel_delta / step_percent
    float        scalar             = -1.0f; // < 0.0f means unchanged
    std::wstring endpoint_id;
    std::wstring app_identity_key;
};

struct CommandResult {
    uint64_t cmd_id        = 0;
    uint32_t drag_version  = 0;
    Status   status        = Status::Ok;
    int32_t  hresult       = 0;
    float    actual_scalar = 0.0f;
    bool     actual_muted  = false;
    CommandKind kind       = CommandKind::None; // C++ completion metadata, no C ABI layout change
};

struct RouteMemoryEntry {
    std::wstring app_identity_key;
    DataFlow     flow = DataFlow::Render;
    std::wstring endpoint_id;
};

struct MirrorSpec {
    uint32_t     target_pid       = 0;
    bool         include_tree     = true;
    std::wstring target_device_id;
    float        gain             = 1.0f; // 0.0..3.0
    bool         muted            = false;
    bool         avoid_native_output = false; // Mini UI: suspend when Windows already plays here.
};

struct MirrorStats {
    uint64_t frames_captured      = 0;
    uint64_t frames_rendered      = 0;
    uint32_t underruns            = 0;
    uint32_t overruns             = 0;
    float    drift_ratio          = 1.0f;
    float    estimated_latency_ms = 0.0f;
    int32_t  last_hr              = 0;
    uint32_t state                = SR_MIRROR_STATE_STOPPED;
};

using EventFn   = void (*)(void* user_ctx, uint32_t event_mask, uint64_t generation, int32_t hr_or_detail) noexcept;
using CommandFn = void (*)(void* user_ctx, const CommandResult& result) noexcept;

struct EngineConfig {
    bool      include_system_sounds   = true;
    bool      watch_sessions_on_idle  = false;
    uint32_t  sync_cluster_ms         = 45;
    EventFn   on_event                = nullptr;
    CommandFn on_command_result       = nullptr;
    void*     user_ctx                = nullptr;
};

// FNV-1a case-insensitive 64-bit hash for wide device IDs / identity keys
inline uint64_t HashWideInsensitive(const wchar_t* s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    if (!s) return h;
    while (*s) {
        wchar_t c = *s++;
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
        h ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace sr::audio
