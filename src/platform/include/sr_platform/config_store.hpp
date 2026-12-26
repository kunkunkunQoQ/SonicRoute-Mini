#pragma once

#include "sr_platform/mini_json.hpp"
#include "sr_platform/win_raii.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sr::platform {

inline constexpr int kMiniConfigSchemaVersion = 1;

struct MiniConfig {
    struct DeviceAlias {
        std::wstring id;
        std::wstring alias;
        bool operator==(const DeviceAlias&) const = default;
    };

    struct SavedRoute {
        std::wstring app_identity_key;
        uint8_t      flow = 0; // 0=Render, 1=Capture
        std::wstring endpoint_id;
        bool operator==(const SavedRoute&) const = default;
    };

    int         schema_version        = kMiniConfigSchemaVersion;
    std::string language; // "" auto, "zh-CN", "en-US"
    int         theme_mode            = 0;     // 0=System, 1=Light, 2=Dark
    int         accent_preset         = 0;     // 0=Blue/Cyan, 1=Green, 2=Rose, 3=Amber, 4=System
    int         backdrop_mode         = 0;     // 0=Acrylic, 1=Mica, 2=Solid
    int         background_opacity    = 50;    // 0..100 (default 50)
    int         row_style             = 1;     // 0=Classic, 1=Compact (default matches SonicRoute screenshot)
    bool        show_peak_meter       = true;
    bool        show_input_routing    = false;
    bool        enable_app_forwarding = true;  // Core always-on multi-output app audio forwarding
    bool        devices_first_open_done = false; // First-open expands device selector once, then defaults collapsed
    bool        device_panel_open     = false; // Persisted open/closed state for independent DeviceVolumesPanel
    int         panel_height_dip      = 520;   // 350..850
    int         pos_mode              = 0;     // 0=DefaultRightEdge, 1=Custom
    int         custom_x_dip          = -1;    // <0 means unset
    int         custom_y_dip          = -1;    // <0 means unset
    int         tray_wheel_mode       = 0;     // Disabled in Mini
    bool        tray_wheel_paused     = false;
    int         volume_step           = 4;     // 1..20
    uint32_t    hotkey_mods           = 0x0003u; // Default: MOD_CONTROL (0x0002) | MOD_ALT (0x0001)
    uint32_t    hotkey_vk             = 0x20u;   // Default: VK_SPACE (Ctrl+Alt+Space)
    bool        launch_on_startup     = false;
    std::vector<std::wstring> hidden_device_ids;
    std::vector<std::wstring> linked_render_device_ids; // PlaybackVolumeLinks["system"] parity
    std::vector<DeviceAlias>  device_aliases;
    std::vector<SavedRoute>   saved_routes;

    bool operator==(const MiniConfig&) const = default;
};

using DeviceAlias = MiniConfig::DeviceAlias;
using SavedRoute  = MiniConfig::SavedRoute;

// Clamps numeric fields, validates enums/language, and deduplicates vectors in-place.
void SanitizeMiniConfig(MiniConfig& cfg);

[[nodiscard]] JsonValue SerializeMiniConfig(const MiniConfig& cfg);
[[nodiscard]] bool DeserializeMiniConfig(const JsonValue& root, MiniConfig& out_cfg);

enum class ConfigLoadStatus : uint8_t {
    LoadedPrimary = 0,
    CreatedDefaults,
    RecoveredFromBackup,
    CorruptResetSafeLatch,
    ReadErrorSafeLatch,
};

// Thread-safe config store with:
//   - .bak fallback + corrupt file quarantine + saves_blocked safety latch
//   - 250 ms coalesced async saver via Win32 SRWLOCK + CONDITION_VARIABLE (0 idle wakeups!)
//   - Lazy worker thread creation (0 threads until first save)
//   - Synchronous FlushNow() on exit
class ConfigStore {
public:
    ConfigStore() noexcept = default;
    explicit ConfigStore(std::wstring config_path, uint32_t debounce_ms = 250) noexcept;
    ~ConfigStore() noexcept;

    ConfigStore(const ConfigStore&) = delete;
    ConfigStore& operator=(const ConfigStore&) = delete;
    ConfigStore(ConfigStore&&) = delete;
    ConfigStore& operator=(ConfigStore&&) = delete;

    void Initialize(std::wstring config_path, uint32_t debounce_ms = 250) noexcept;
    void Shutdown() noexcept;

    // Loads config synchronously with .bak recovery and corrupt quarantine.
    ConfigLoadStatus Load();

    // Thread-safe snapshot read.
    [[nodiscard]] MiniConfig Snapshot() const;

    // Replaces entire config, sanitizes it, and schedules a debounced atomic save unless saves_blocked.
    void Update(const MiniConfig& next, bool schedule_save = true);

    // Zero-std::function in-place mutator: runs fn(MiniConfig&), sanitizes, and schedules debounced save.
    template <typename Fn>
    void Modify(Fn&& fn, bool schedule_save = true) {
        SrwExclusiveGuard guard(lock_);
        fn(config_);
        SanitizeMiniConfig(config_);
        ++generation_;
        if (schedule_save && !saves_blocked_) {
            ScheduleSaveLocked();
        }
    }

    // Synchronous atomic flush. If force == false, only writes when dirty.
    // Returns false if saves_blocked or if disk write failed.
    bool FlushNow(bool force = false);

    [[nodiscard]] bool IsSavesBlocked() const noexcept;
    void ClearSavesBlocked() noexcept;

    [[nodiscard]] ConfigLoadStatus LastLoadStatus() const noexcept;
    [[nodiscard]] std::wstring LastQuarantinedPath() const;
    [[nodiscard]] const std::wstring& ConfigPath() const noexcept { return config_path_; }
    [[nodiscard]] uint64_t WriteCount() const noexcept;
    [[nodiscard]] DWORD LastWriteError() const noexcept;

private:
    static DWORD WINAPI SaverThreadProc(LPVOID param) noexcept;
    void SaverLoop() noexcept;
    void ScheduleSaveLocked() noexcept;
    void EnsureWorkerStartedLocked() noexcept;

    std::wstring     config_path_;
    uint32_t         debounce_ms_        = 250;

    mutable SrwLock  lock_;
    SrwLock          write_io_lock_; // Always acquired BEFORE lock_ when serializing disk writes
    ConditionVar     cv_;
    UniqueHandle     worker_thread_;

    MiniConfig       config_{};
    ConfigLoadStatus last_load_status_   = ConfigLoadStatus::CreatedDefaults;
    std::wstring     quarantined_path_;
    uint64_t         generation_         = 0;
    uint64_t         flushed_generation_ = 0;
    uint64_t         write_count_        = 0;
    ULONGLONG        deadline_tick_      = 0;
    DWORD            last_write_error_   = ERROR_SUCCESS;
    bool             dirty_              = false; // Scheduled async save, separate from unflushed generations
    bool             stop_               = false;
    bool             saves_blocked_      = false;
};

} // namespace sr::platform
