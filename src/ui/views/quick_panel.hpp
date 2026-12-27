#pragma once

#include "gfx/icon_atlas.hpp"
#include "sr_audio/engine.hpp"
#include "sr_platform/config_store.hpp"
#include "sr_platform/volume_link.hpp"
#include "views/panel_window_base.hpp"
#include "views/ui_toolkit.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sr::ui {

struct QuickPanelCallbacks {
    void (*on_toggle_device_panel)(void* ctx)                                                            = nullptr;
    void (*on_toggle_settings_panel)(void* ctx)                                                          = nullptr;
    void (*on_open_master_combo)(void* ctx, RECT anchor_screen_px, float width_dip)                      = nullptr;
    void (*on_close_master_combo)(void* ctx)                                                             = nullptr;
    void (*on_open_volume_preset)(void* ctx, POINT screen_pt, bool is_master, uint32_t pid,
                                  const wchar_t* ep_id, float cur_scalar, bool cur_muted)                = nullptr;
    void (*on_begin_endpoint_drag)(void* ctx)                                                            = nullptr;
    void (*on_end_endpoint_drag)(void* ctx)                                                              = nullptr;
    void (*on_set_endpoint_volume)(void* ctx, const wchar_t* ep_id, sr::audio::DataFlow flow,
                                   float scalar, sr::audio::MuteOp mute_op, uint32_t drag_ver)           = nullptr;
    void (*on_set_app_volume)(void* ctx, uint32_t pid, float scalar, sr::audio::MuteOp mute_op,
                              uint32_t drag_ver)                                                         = nullptr;
    void (*on_set_app_route)(void* ctx, uint32_t pid, sr::audio::DataFlow flow,
                             const wchar_t* ep_id, const wchar_t* app_key)                               = nullptr;
    void (*on_toggle_app_mirror)(void* ctx, uint32_t pid, const wchar_t* ep_id)                          = nullptr;
    void (*on_toggle_global_mic_mute)(void* ctx)                                                         = nullptr;
    void (*on_refresh_requested)(void* ctx)                                                              = nullptr;
    void (*on_height_committed)(void* ctx, int height_dip)                                               = nullptr;
    void (*on_custom_pos_committed)(void* ctx, int x_dip, int y_dip)                                     = nullptr;
    void (*on_geometry_changed)(void* ctx)                                                               = nullptr;
    void (*on_close_requested)(void* ctx)                                                                = nullptr;
    void (*on_device_lost)(void* ctx)                                                                    = nullptr;
};

// Computes 4-edge smart taskbar / auto-hide / custom anchored screen rectangle (in physical pixels).
[[nodiscard]] RECT ComputeTaskbarAnchoredRect(
    POINT  tray_hint_pt,
    bool   has_tray_rect,
    RECT   tray_icon_rect,
    float  width_dip,
    float  height_dip,
    int    pos_mode,
    int    custom_x_dip,
    int    custom_y_dip,
    float* out_dpi = nullptr) noexcept;

// High-fidelity Direct2D Quick Panel faithfully restoring SonicRoute QuickPanelWindow.cs layout & micro-interactions.
class QuickPanel final : public PanelWindowBase {
public:
    static constexpr float kPanelWidthDip = 366.0f;
    static constexpr float kMinHeightDip  = 350.0f;
    static constexpr float kMaxHeightDip  = 850.0f;

    QuickPanel() noexcept = default;
    ~QuickPanel() noexcept override = default;

    void Bind(
        sr::audio::AudioEngine*    engine,
        const QuickPanelCallbacks& cb,
        void*                      cb_ctx) noexcept;

    void SyncState(
        sr::audio::SnapshotPtr          snap,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal,
        IconAtlas*                      icons,
        bool                            device_panel_open,
        bool                            settings_panel_open,
        bool                            combo_popup_open = false) noexcept;

    void ShowAnchored(
        HINSTANCE                       hinst,
        HWND                            tray_host_hwnd,
        UINT                            dismiss_msg,
        GpuContext&                     gpu,
        IconAtlas*                      icons,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal,
        POINT                           tray_hint_pt,
        bool                            has_tray_rect,
        RECT                            tray_icon_rect,
        bool                            device_panel_open,
        bool                            settings_panel_open,
        bool                            activate) noexcept;

    void SetToast(std::wstring text, bool is_error) noexcept;
    void ClearToast() noexcept;
    void SetPinned(bool pinned) noexcept { pinned_ = pinned; InvalidateRender(); }
    [[nodiscard]] bool IsPinned() const noexcept { return pinned_; }

    void BeginRepositionMode() noexcept;
    void CancelRepositionMode() noexcept;
    void RepositionToConfigured(const sr::platform::MiniConfig& cfg) noexcept;
    [[nodiscard]] bool IsRepositionMode() const noexcept { return reposition_mode_; }

    void ApplyOptimisticEndpoints(
        const std::vector<sr::platform::LinkedWriteAction>& actions,
        uint32_t                                            drag_ver) noexcept;
    void NotifyCommandCompleted(const sr::audio::CommandResult& res) noexcept;
    void RetireCompletedOptimistic(uint32_t completed_ver) noexcept;
    [[nodiscard]] bool NeedsAnimation() const noexcept override;

protected:
    void OnRender(PanelSurface& surf, GpuContext& gpu) noexcept override;
    void OnHidePanel() noexcept override;
    void OnPointerMove(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnPointerLeave() noexcept override;
    void OnCaptureLost() noexcept override;
    void OnLButtonDown(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnLButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnRButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept override;
    void OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM keys) noexcept override;
    void OnKeyDown(WPARAM vk, LPARAM lparam) noexcept override;
    void OnDpiChanged(float new_dpi) noexcept override;
    void OnEscapePressed() noexcept override;
    void OnCustomMessage(UINT msg, WPARAM wParam, LPARAM lParam, bool& handled, LRESULT& result) noexcept override;
    void OnDeviceLostDetected() noexcept override;
    HCURSOR ResolveCursor(float x_dip, float y_dip) const noexcept override;

private:
    struct SmoothPeakEntry {
        uint32_t key   = 0;
        float    level = 0.0f;
    };

    struct DragSliderState {
        bool         dragging         = false;
        bool         holding_guard    = false;
        bool         is_master        = false;
        uint32_t     pid              = 0;
        std::wstring endpoint_id;
        RectF        slider_rect{};
        uint32_t     drag_version     = 0;
        float        optimistic_val   = 0.0f;
        ULONGLONG    guard_until_tick = 0;
    };

    [[nodiscard]] float ReadAndSmoothPeak(uint32_t key, uint32_t peak_slot, float dt_sec) noexcept;
    [[nodiscard]] float EffectiveMasterVolume(const sr::audio::EndpointInfo& ep) const noexcept;
    [[nodiscard]] bool  EffectiveMasterMuted(const sr::audio::EndpointInfo& ep) const noexcept;
    [[nodiscard]] float EffectiveAppVolume(const sr::audio::AppAudioInfo& app) const noexcept;
    [[nodiscard]] float ComputeExpandedDrawerHeight(
        GpuContext&                                        gpu,
        const std::vector<const sr::audio::EndpointInfo*>& outputs,
        float                                              avail_w) const noexcept;

    void DispatchSliderDragValue(float x_dip) noexcept;
    void ActivateHitItem(const HitItem& hit, bool ctrl_down = false) noexcept;
    [[nodiscard]] bool AdjustFocusedSliderByPercent(int delta_pct, bool absolute = false) noexcept;
    void MoveKeyboardFocus(bool reverse) noexcept;

    sr::audio::AudioEngine*  engine_            = nullptr;
    QuickPanelCallbacks      cb_{};
    void*                    cb_ctx_            = nullptr;
    IconAtlas*               icons_             = nullptr;

    sr::audio::SnapshotPtr   snap_;
    sr::platform::MiniConfig cfg_{};
    ThemePalette             pal_{};
    bool                     device_panel_open_   = false;
    bool                     settings_panel_open_ = false;
    bool                     combo_popup_open_    = false;
    bool                     pinned_            = false;
    bool                     reposition_mode_   = false;
    RECT                     reposition_orig_rc_{};

    std::wstring             toast_text_;
    bool                     toast_is_error_    = false;

    HitMap                   hits_;
    HitItem                  hover_item_{};
    bool                     has_hover_         = false;
    HitItem                  pressed_item_{};
    bool                     has_pressed_       = false;
    HitItem                  focus_item_{};
    bool                     show_focus_        = false;

    // Scroll & drawer expand animation (180ms expand / 140ms collapse cubic ease matching QuickPanelWindow.cs)
    float                    scroll_y_          = 0.0f;
    float                    apps_content_h_    = 0.0f;
    RectF                    apps_viewport_rc_{};
    uint32_t                 expanded_pid_      = 0;
    uint32_t                 collapsing_pid_    = 0;
    int64_t                  expand_start_qpc_  = 0;
    float                    expand_duration_ms_ = 180.0f;
    bool                     expand_animating_  = false;
    float                    expand_progress_   = 0.0f;

    // Peak smoothing state
    std::vector<SmoothPeakEntry> smooth_peaks_;
    int64_t                  last_frame_qpc_    = 0;
    bool                     any_peak_nonzero_  = false;

    // Optimistic slider drag & monotonic drag_version anti-snapback guard
    struct OptimisticMasterState {
        std::wstring endpoint_id;
        float        scalar           = -1.0f;
        int8_t       muted            = -1;
        uint32_t     drag_version     = 0;
        ULONGLONG    guard_until_tick = 0;
    };
    DragSliderState          drag_{};
    OptimisticMasterState    opt_master_{};
    uint32_t                 next_drag_ver_     = 1;

    // Top/bottom height resize or window reposition drag
    enum class WindowDragKind : uint8_t { None = 0, ResizeTop, ResizeBottom, MoveWindow, Scrollbar };
    WindowDragKind           win_drag_          = WindowDragKind::None;
    POINT                    drag_start_screen_{};
    RECT                     drag_start_rect_{};
};

} // namespace sr::ui
