#pragma once

#include "views/panel_window_base.hpp"
#include "views/ui_toolkit.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sr::ui {

struct PopupChoiceItem {
    std::wstring id;
    std::wstring label;
    bool         selected = false;
    bool         disabled = false;
};

using ComboSelectFn = void (*)(void* ctx, size_t index, const std::wstring& id);
using ComboClosedFn = void (*)(void* ctx);

// Verbatim ComboPopupWindow.cs: 39 DIP rows, r=9 outer / r=7 inner, Accent + OnAccent highlight,
// Headphones glyph, full keyboard navigation (Up/Down/Home/End/PageUp/PageDown/Enter/Space/Esc).
class ComboPopupWindow final : public PanelWindowBase {
public:
    ComboPopupWindow() noexcept = default;
    ~ComboPopupWindow() noexcept override = default;

    void ShowMenu(
        HINSTANCE                    hinst,
        HWND                         tray_host_hwnd,
        UINT                         dismiss_msg,
        GpuContext&                  gpu,
        const ThemePalette&          pal,
        BackdropPreference           backdrop_pref,
        RECT                         anchor_screen_px,
        float                        width_dip,
        std::vector<PopupChoiceItem> items,
        ComboSelectFn                on_select,
        ComboClosedFn                on_closed,
        void*                        cb_ctx,
        void (*on_device_lost)(void* ctx));

    void SetPalette(const ThemePalette& pal) noexcept { pal_ = pal; InvalidateRender(); }

protected:
    void OnRender(PanelSurface& surf, GpuContext& gpu) noexcept override;
    void OnPointerMove(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnPointerLeave() noexcept override;
    void OnLButtonDown(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnLButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM keys) noexcept override;
    void OnKeyDown(WPARAM vk, LPARAM lparam) noexcept override;
    void OnEscapePressed() noexcept override;
    void OnDeviceLostDetected() noexcept override;

private:
    void EnsureItemVisible(int idx) noexcept;

    ThemePalette                 pal_{};
    std::vector<PopupChoiceItem> items_;
    HitMap                       hits_;
    int                          hover_idx_      = -1;
    int                          focused_idx_    = -1;
    int                          pressed_idx_    = -1;
    float                        scroll_y_       = 0.0f;
    float                        content_h_      = 0.0f;
    ComboSelectFn                on_select_      = nullptr;
    ComboClosedFn                on_closed_      = nullptr;
    void*                        cb_ctx_         = nullptr;
    void (*on_device_lost_)(void* ctx)           = nullptr;
};

using VolumePresetSelectFn = void (*)(void* ctx, float scalar, bool toggle_mute);
using VolumePresetClosedFn = void (*)(void* ctx);

// Verbatim PopupMenuWindow.cs right-click preset menu: 25% / 50% / 75% / 100%, r=6 outer, 30 DIP rows,
// NavHover highlight, trailing 12x12 Check icon, keyboard Up/Down/Enter/Esc.
class VolumePresetPopupWindow final : public PanelWindowBase {
public:
    VolumePresetPopupWindow() noexcept = default;
    ~VolumePresetPopupWindow() noexcept override = default;

    void ShowPresets(
        HINSTANCE            hinst,
        HWND                 tray_host_hwnd,
        UINT                 dismiss_msg,
        GpuContext&          gpu,
        const ThemePalette&  pal,
        BackdropPreference   backdrop_pref,
        POINT                screen_pt,
        float                current_scalar,
        bool                 current_muted,
        VolumePresetSelectFn on_select,
        VolumePresetClosedFn on_closed,
        void*                cb_ctx,
        void (*on_device_lost)(void* ctx));

    void SetPalette(const ThemePalette& pal) noexcept { pal_ = pal; InvalidateRender(); }

protected:
    void OnRender(PanelSurface& surf, GpuContext& gpu) noexcept override;
    void OnPointerMove(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnPointerLeave() noexcept override;
    void OnLButtonDown(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnLButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnKeyDown(WPARAM vk, LPARAM lparam) noexcept override;
    void OnEscapePressed() noexcept override;
    void OnDeviceLostDetected() noexcept override;

private:
    void ActivateRow(int idx) noexcept;

    ThemePalette         pal_{};
    HitMap               hits_;
    int                  hover_idx_      = -1;
    int                  focused_idx_    = -1;
    int                  pressed_idx_    = -1;
    float                current_scalar_ = 1.0f;
    bool                 current_muted_  = false;
    VolumePresetSelectFn on_select_      = nullptr;
    VolumePresetClosedFn on_closed_      = nullptr;
    void*                cb_ctx_         = nullptr;
    void (*on_device_lost_)(void* ctx)   = nullptr;
};

using InlineEditCommitFn = void (*)(void* ctx, const std::wstring& device_id, const std::wstring& new_text, bool committed);

// Owned borderless Win32 Unicode EDIT popup layered cleanly over DirectComposition ExtraPanel bounds.
// Avoids WS_EX_NOREDIRECTIONBITMAP child-GDI invisibility and provides full IME, Ctrl+A, themed colors, and safe focus teardown.
class InlineEditOverlay {
public:
    InlineEditOverlay() noexcept = default;
    ~InlineEditOverlay() noexcept { Cancel(); }

    InlineEditOverlay(const InlineEditOverlay&) = delete;
    InlineEditOverlay& operator=(const InlineEditOverlay&) = delete;

    bool Begin(
        HWND                parent_hwnd,
        HWND                tray_host_hwnd,
        UINT                dismiss_msg,
        HINSTANCE           hinst,
        RECT                screen_px,
        float               dpi,
        const ThemePalette& pal,
        std::wstring        device_id,
        const std::wstring& initial_text,
        InlineEditCommitFn  on_finish,
        void*               cb_ctx) noexcept;

    void Commit() noexcept;
    void Cancel() noexcept;
    [[nodiscard]] bool IsActive() const noexcept { return host_hwnd_ != nullptr && edit_hwnd_ != nullptr; }
    [[nodiscard]] HWND HostHwnd() const noexcept { return host_hwnd_; }
    [[nodiscard]] HWND Hwnd() const noexcept { return edit_hwnd_; }
    [[nodiscard]] const std::wstring& ActiveDeviceId() const noexcept { return device_id_; }

private:
    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    static LRESULT CALLBACK EditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    void ScheduleCommitClose() noexcept;
    void Finish(bool commit, bool restore_owner_focus, bool post_dismiss_check) noexcept;

    HWND               parent_hwnd_     = nullptr;
    HWND               tray_host_hwnd_  = nullptr;
    UINT               dismiss_msg_     = 0;
    HWND               host_hwnd_       = nullptr;
    HWND               edit_hwnd_       = nullptr;
    HFONT              font_            = nullptr;
    HBRUSH             bg_brush_        = nullptr;
    HBRUSH             border_brush_    = nullptr;
    COLORREF           bg_color_        = RGB(255, 255, 255);
    COLORREF           fg_color_        = RGB(31, 41, 55);
    int                border_px_       = 2;
    WNDPROC            orig_proc_       = nullptr;
    std::wstring       device_id_;
    InlineEditCommitFn on_finish_       = nullptr;
    void*              cb_ctx_          = nullptr;
    bool               finishing_       = false;
    bool               closing_pending_ = false;
    bool               ime_composing_   = false;
};

} // namespace sr::ui
