#pragma once

#include "gfx/gpu_lifecycle.hpp"
#include "shell/tray_wheel_hook.hpp"
#include "sr_platform/single_instance.hpp"
#include "sr_platform/win_raii.hpp"

#include <shellapi.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace sr::ui {

inline constexpr UINT WM_APP_TRAY_ICON      = WM_APP + 1;
inline constexpr UINT WM_APP_TRAY_WHEEL     = WM_APP + 2;
inline constexpr UINT WM_APP_AUDIO_EVENT    = WM_APP + 3;
inline constexpr UINT WM_APP_AUDIO_CMD_RES  = WM_APP + 4;
inline constexpr UINT WM_APP_CHECK_DISMISS  = WM_APP + 5;
inline constexpr UINT WM_APP_ICONS_READY    = WM_APP + 6;

inline constexpr UINT_PTR kTimerGpuCooldown  = 1;
inline constexpr UINT_PTR kTimerStatusToast  = 2;
inline constexpr UINT_PTR kTimerTrayAddRetry = 3;
inline constexpr int      kGlobalHotkeyId    = 0x5352;

struct TrayHostCallbacks {
    void (*on_tray_left_click)(void* ctx, POINT pt)                                 = nullptr;
    void (*on_tray_right_click)(void* ctx, POINT pt)                                = nullptr;
    void (*on_tray_middle_click)(void* ctx)                                         = nullptr;
    void (*on_tray_wheel)(void* ctx, WheelBucket bucket, int32_t delta)             = nullptr;
    void (*on_ipc_command)(void* ctx, const sr::platform::IpcReceivedCommand& cmd)  = nullptr;
    void (*on_hotkey)(void* ctx)                                                    = nullptr;
    void (*on_power_resume)(void* ctx)                                              = nullptr;
    void (*on_theme_changed)(void* ctx)                                             = nullptr;
    void (*on_display_changed)(void* ctx)                                           = nullptr;
    void (*on_audio_event)(void* ctx)                                               = nullptr;
    void (*on_audio_cmd_result)(void* ctx)                                          = nullptr;
    void (*on_check_dismiss)(void* ctx)                                             = nullptr;
    void (*on_icons_ready)(void* ctx)                                               = nullptr;
    void (*on_timer)(void* ctx, UINT_PTR timer_id)                                  = nullptr;
    void (*on_session_end)(void* ctx)                                               = nullptr;
};

// Invisible top-level Win32 message/tray host window.
// Strictly cold-start safe: ZERO D2D/D3D/DXGI/DWrite/DComp/WIC dependencies.
class TrayHostWindow {
public:
    TrayHostWindow() noexcept = default;
    ~TrayHostWindow() noexcept { Destroy(); }

    TrayHostWindow(const TrayHostWindow&) = delete;
    TrayHostWindow& operator=(const TrayHostWindow&) = delete;

    bool Create(
        HINSTANCE                          hinst,
        const sr::platform::InstanceNames& instance_names,
        const TrayHostCallbacks&           callbacks,
        void*                              cb_ctx);

    void Destroy() noexcept;

    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] HINSTANCE Hinst() const noexcept { return hinst_; }
    [[nodiscard]] bool IsTrayIconAdded() const noexcept { return tray_added_; }

    // Pure GDI monochrome icon update & cached tooltip update
    void UpdateTrayIcon(bool muted, bool force_rebuild = false) noexcept;
    void UpdateTooltip(std::wstring_view text) noexcept;
    [[nodiscard]] bool GetTrayIconRect(RECT& out_rect) const noexcept;
    [[nodiscard]] NOTIFYICONIDENTIFIER MakeIconIdentifier() const noexcept;

    // Hotkey & one-shot timer helpers
    [[nodiscard]] bool UpdateGlobalHotkey(uint32_t mods, uint32_t vk) noexcept;
    void ArmOneShotTimer(UINT_PTR timer_id, uint32_t delay_ms) noexcept;
    void KillHostTimer(UINT_PTR timer_id) noexcept;

    // Opt-in tray wheel hook & Dormant-by-default GPU lifecycle controller
    [[nodiscard]] TrayWheelHook& WheelHook() noexcept { return wheel_hook_; }
    [[nodiscard]] GpuLifecycleController& GpuLifecycle() noexcept { return gpu_lifecycle_; }
    [[nodiscard]] const GpuLifecycleController& GpuLifecycle() const noexcept { return gpu_lifecycle_; }

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    bool AddOrRestoreTrayIcon() noexcept;
    void ScheduleTrayAddRetry() noexcept;
    void RemoveTrayIcon() noexcept;
    HICON CreateAdaptedTrayIcon(bool dark_taskbar, bool muted) noexcept;
    [[nodiscard]] bool QueryTaskbarDarkMode() const noexcept;

    HINSTANCE              hinst_              = nullptr;
    HWND                   hwnd_               = nullptr;
    std::wstring           class_name_;
    UINT                   taskbar_created_msg_ = 0;

    TrayHostCallbacks      callbacks_{};
    void*                  cb_ctx_             = nullptr;

    HICON                  tray_icon_          = nullptr;
    bool                   tray_added_         = false;
    bool                   v4_active_          = true;
    uint32_t               tray_add_retries_   = 0;
    bool                   last_dark_taskbar_  = true;
    bool                   last_muted_state_   = false;
    std::wstring           cached_tooltip_;

    bool                   hotkey_registered_  = false;
    uint32_t               hotkey_mods_        = 0;
    uint32_t               hotkey_vk_          = 0;
    UINT                   last_left_evt_      = 0;
    ULONGLONG              last_left_tick_     = 0;
    UINT                   last_context_evt_   = 0;
    ULONGLONG              last_context_tick_  = 0;

    TrayWheelHook          wheel_hook_;
    GpuLifecycleController gpu_lifecycle_;
};

} // namespace sr::ui
