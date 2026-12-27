#pragma once

#include "sr_audio/engine.hpp"
#include "sr_platform/app_paths.hpp"
#include "sr_platform/config_store.hpp"
#include "views/panel_window_base.hpp"
#include "views/popup_overlays.hpp"
#include "views/ui_toolkit.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sr::ui {

enum class SettingChoiceId : uint32_t {
    Language = 1,
    Theme    = 2,
    Accent   = 3,
    Backdrop = 4,
    RowStyle = 5, // sub_id: 0 = Compact (row_style=1), 1 = Classic (row_style=0)
};

enum class SettingToggleId : uint32_t {
    ShowPeakMeter   = 1,
    LaunchOnStartup = 3,
};

struct MiniSettingsCallbacks {
    void (*on_set_default_device)(void* ctx, const wchar_t* ep_id, sr::audio::DataFlow flow, bool include_comms) = nullptr;
    void (*on_toggle_device_hidden)(void* ctx, const wchar_t* ep_id)                                             = nullptr;
    void (*on_set_device_alias)(void* ctx, const wchar_t* ep_id, const wchar_t* alias)                           = nullptr;
    void (*on_devices_first_open_seen)(void* ctx)                                                                = nullptr;
    void (*on_show_all_hidden)(void* ctx)                                                                        = nullptr;
    void (*on_reset_all_routes)(void* ctx)                                                                       = nullptr;
    void (*on_setting_choice)(void* ctx, SettingChoiceId id, int value)                                          = nullptr;
    void (*on_setting_toggle)(void* ctx, SettingToggleId id)                                                     = nullptr;
    void (*on_setting_opacity)(void* ctx, int opacity_percent)                                                   = nullptr;
    void (*on_setting_hotkey)(void* ctx, uint32_t mods, uint32_t vk)                                             = nullptr;
    void (*on_hotkey_recording_changed)(void* ctx, bool recording)                                               = nullptr;
    void (*on_trigger_adjust_pos)(void* ctx)                                                                     = nullptr;
    void (*on_reset_panel_pos)(void* ctx)                                                                        = nullptr;
    void (*on_open_data_folder)(void* ctx)                                                                       = nullptr;
    void (*on_exit_app)(void* ctx)                                                                               = nullptr;
    void (*on_close_requested)(void* ctx)                                                                        = nullptr;
    void (*on_device_lost)(void* ctx)                                                                            = nullptr;
};

// Pure independent Mini Settings window (Plan A: Fluent Grouped Inset Cards, zero tab bar).
// Always docks strictly on the LEFT of QuickPanel with exact matching height & top/bottom edges
// (or anchors cleanly to screen right when opened standalone from tray right-click).
class MiniSettingsPanel final : public PanelWindowBase {
public:
    static constexpr float kPanelWidthDip = 366.0f;
    static constexpr float kDockGapDip    = 6.0f;
    static constexpr float kHeaderHDip    = 40.0f;

    MiniSettingsPanel() noexcept = default;
    ~MiniSettingsPanel() noexcept override = default;

    void Bind(
        const sr::platform::AppPaths* paths,
        const MiniSettingsCallbacks&  cb,
        void*                         cb_ctx) noexcept;

    void SyncState(
        sr::audio::SnapshotPtr          snap,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal) noexcept;

    void ShowDockedLeftOf(
        HINSTANCE                       hinst,
        HWND                            tray_host_hwnd,
        UINT                            dismiss_msg,
        GpuContext&                     gpu,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal,
        RECT                            quick_panel_screen_px,
        bool                            activate) noexcept;

    void ShowStandalone(
        HINSTANCE                       hinst,
        HWND                            tray_host_hwnd,
        UINT                            dismiss_msg,
        GpuContext&                     gpu,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal,
        POINT                           tray_hint_pt,
        bool                            has_tray_rect,
        RECT                            tray_icon_rect,
        bool                            activate) noexcept;

    void RepositionDockedLeftOf(RECT quick_panel_screen_px) noexcept;
    void CancelInlineEdit() noexcept { inline_edit_.Cancel(); }
    [[nodiscard]] bool IsInlineEditActive() const noexcept { return inline_edit_.IsActive(); }
    [[nodiscard]] HWND InlineEditHostHwnd() const noexcept { return inline_edit_.HostHwnd(); }
    [[nodiscard]] HWND InlineEditHwnd() const noexcept { return inline_edit_.Hwnd(); }
    [[nodiscard]] bool IsRecordingHotkey() const noexcept { return visible_ && recording_hotkey_; }

protected:
    void OnRender(PanelSurface& surf, GpuContext& gpu) noexcept override;
    void OnHidePanel() noexcept override;
    void OnPointerMove(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnPointerLeave() noexcept override;
    void OnCaptureLost() noexcept override {
        dragging_opacity_ = false;
        scrollbar_drag_ = false;
        has_pressed_ = false;
    }
    void OnLButtonDown(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnLButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM keys) noexcept override;
    void OnKeyDown(WPARAM vk, LPARAM lparam) noexcept override;
    void OnSysKeyDown(WPARAM vk, LPARAM lparam) noexcept override;
    void OnSysChar(WPARAM ch, LPARAM lparam, bool& handled) noexcept override;
    void OnEscapePressed() noexcept override;
    void OnDeviceLostDetected() noexcept override;
    [[nodiscard]] bool PreferShadowFreeCorners() const noexcept override { return true; }
    HCURSOR ResolveCursor(float x_dip, float y_dip) const noexcept override;

private:
    [[nodiscard]] RECT SolveLeftDockRect(RECT anchor_px, float mon_dpi) const noexcept;
    void RenderSettingsContent(PanelSurface& surf, GpuContext& gpu, RectF view_rc) noexcept;
    void RenderStickyFooter(PanelSurface& surf, GpuContext& gpu, RectF footer_rc) noexcept;
    void ApplyDevicesInitialFoldState(bool fresh_open) noexcept;
    void DispatchOpacityDrag(float x_dip) noexcept;
    void SetRecordingHotkey(bool active) noexcept;
    void HandleHotkeyCapture(WPARAM vk) noexcept;

    static void OnInlineEditDoneThunk(void* ctx, const std::wstring& dev_id, const std::wstring& text, bool committed);

    const sr::platform::AppPaths* paths_              = nullptr;
    HINSTANCE                     hinst_              = nullptr;
    MiniSettingsCallbacks         cb_{};
    void*                         cb_ctx_             = nullptr;

    sr::audio::SnapshotPtr        snap_;
    sr::platform::MiniConfig      cfg_{};
    ThemePalette                  pal_{};

    bool                          recording_hotkey_      = false;
    bool                          swallow_next_syschar_  = false;
    bool                          devices_expanded_      = false;
    bool                          dragging_opacity_      = false;
    RectF                         opacity_slider_rc_{};
    int                           optimistic_opacity_    = 50;
    std::wstring                  inline_edit_dev_on_down_;

    HitMap                        hits_;
    HitItem                       hover_item_{};
    bool                          has_hover_          = false;
    HitItem                       pressed_item_{};
    bool                          has_pressed_        = false;

    float                         scroll_y_           = 0.0f;
    float                         content_h_          = 0.0f;
    RectF                         viewport_rc_{};
    bool                          scrollbar_drag_     = false;

    std::vector<std::wstring>     row_device_ids_;
    std::vector<RectF>            row_edit_rects_;
    InlineEditOverlay             inline_edit_;
};

} // namespace sr::ui
