#pragma once

#include "sr_platform/win_raii.hpp"

#include <shellapi.h>

#include <atomic>
#include <cstdint>

namespace sr::ui {

enum class WheelBucket : uint8_t {
    Plain    = 0, // Foreground / active app render volume
    Shift    = 1, // System default render volume (swallowed)
    Alt      = 2, // Cycle foreground / active app output
    AltShift = 3, // Cycle system default output
    Count    = 4,
};

// Opt-in WH_MOUSE_LL hook:
//   - Installed ONLY when mode != 0 && !paused
//   - Uninstalled immediately when paused/disabled
//   - Zero graphics/COM dependencies; fast-path CallNextHookEx on non-wheel messages
class TrayWheelHook {
public:
    TrayWheelHook() noexcept = default;
    ~TrayWheelHook() noexcept { Shutdown(); }

    TrayWheelHook(const TrayWheelHook&) = delete;
    TrayWheelHook& operator=(const TrayWheelHook&) = delete;

    void Configure(
        HWND                        target_hwnd,
        UINT                        notify_msg,
        const NOTIFYICONIDENTIFIER& icon_id,
        int                         mode,
        bool                        paused) noexcept;

    void UpdateIconIdentifier(const NOTIFYICONIDENTIFIER& icon_id) noexcept;
    void InvalidateIconRectCache() noexcept;
    void NotifyExplorerHover(POINT pt) noexcept;
    void Shutdown() noexcept;

    [[nodiscard]] bool IsInstalled() const noexcept { return hook_ != nullptr; }
    [[nodiscard]] int32_t ConsumeBucketDelta(WheelBucket bucket) noexcept;

private:
    static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept;
    LRESULT HandleMouseEvent(WPARAM wParam, const MSLLHOOKSTRUCT& ms) noexcept;

    [[nodiscard]] bool IsPointOverTrayTarget(POINT pt) noexcept;
    [[nodiscard]] bool IsOverTaskbarOrOverflowWindow(POINT pt) const noexcept;
    [[nodiscard]] bool TryGetCachedIconRect(RECT& out_rect) noexcept;

    HHOOK                hook_             = nullptr;
    HWND                 target_hwnd_      = nullptr;
    UINT                 notify_msg_       = 0;
    NOTIFYICONIDENTIFIER icon_id_{};
    int                  mode_             = 0; // 0=Off, 1=IconOnly, 2=TrayArea
    bool                 paused_           = false;

    RECT                 cached_icon_rect_{};
    bool                 icon_rect_valid_  = false;
    ULONGLONG            icon_rect_tick_   = 0;

    POINT                hover_anchor_{};
    bool                 hover_valid_      = false;
    ULONGLONG            hover_tick_       = 0;

    std::atomic<int32_t> bucket_deltas_[4]{};

    static TrayWheelHook* s_active_instance_;
};

} // namespace sr::ui
