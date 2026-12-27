#pragma once

#include "sr_audio/engine.hpp"
#include "sr_platform/config_store.hpp"
#include "sr_platform/volume_link.hpp"
#include "views/panel_window_base.hpp"
#include "views/ui_toolkit.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace sr::ui {

enum class DeviceDockSide : uint8_t {
    Above = 0,
    Left  = 1,
    Right = 2,
};

struct DeviceVolumesCallbacks {
    void (*on_set_default_device)(void* ctx, const wchar_t* ep_id, sr::audio::DataFlow flow, bool include_comms) = nullptr;
    void (*on_toggle_device_link)(void* ctx, const wchar_t* ep_id)                                               = nullptr;
    void (*on_begin_endpoint_drag)(void* ctx)                                                                    = nullptr;
    void (*on_end_endpoint_drag)(void* ctx)                                                                      = nullptr;
    void (*on_set_endpoint_volume)(void* ctx, const wchar_t* ep_id, sr::audio::DataFlow flow,
                                   float scalar, sr::audio::MuteOp mute_op, uint32_t drag_ver)                   = nullptr;
    void (*on_open_volume_preset)(void* ctx, POINT screen_pt, const wchar_t* ep_id, sr::audio::DataFlow flow,
                                  float cur_scalar, bool cur_muted)                                              = nullptr;
    void (*on_close_requested)(void* ctx)                                                                        = nullptr;
    void (*on_device_lost)(void* ctx)                                                                            = nullptr;
};

// Pure independent playback Device Volumes popup window (zero settings tabs).
// Smart docking policy:
//   - Few visible devices (fits cleanly above QuickPanel, <= 5 devices): docks ABOVE QuickPanel
//     with exact content-fitted height and matching width.
//   - Many visible devices (or insufficient space above): docks on the LEFT of QuickPanel
//     with exact pixel-for-pixel matching height and top/bottom alignment.
class DeviceVolumesPanel final : public PanelWindowBase {
public:
    static constexpr float kPanelWidthDip = 366.0f;
    static constexpr float kDockGapDip    = 6.0f;
    static constexpr float kHeaderHDip    = 36.0f;
    static constexpr float kRowHDip       = 56.0f;
    static constexpr int   kMaxAboveDevices = 5;

    DeviceVolumesPanel() noexcept = default;
    ~DeviceVolumesPanel() noexcept override = default;

    void Bind(
        sr::audio::AudioEngine*       engine,
        const DeviceVolumesCallbacks& cb,
        void*                         cb_ctx) noexcept;

    void SyncState(
        sr::audio::SnapshotPtr          snap,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal) noexcept;

    // Shows docked to QuickPanel. If left_occupied_px is non-null (MiniSettingsPanel open on left)
    // and this panel must dock on the left, attempts to dock to the left of left_occupied_px;
    // sets *out_needs_clear_left = true if screen width cannot fit all 3 panels side-by-side.
    void ShowDockedTo(
        HINSTANCE                       hinst,
        HWND                            tray_host_hwnd,
        UINT                            dismiss_msg,
        GpuContext&                     gpu,
        const sr::platform::MiniConfig& cfg,
        const ThemePalette&             pal,
        RECT                            quick_panel_screen_px,
        const RECT*                     left_occupied_px,
        bool                            activate,
        bool*                           out_needs_clear_left = nullptr) noexcept;

    void RepositionDockedTo(
        RECT        quick_panel_screen_px,
        const RECT* left_occupied_px     = nullptr,
        bool*       out_needs_clear_left = nullptr) noexcept;

    [[nodiscard]] bool CanFitBesideLeft(RECT quick_panel_screen_px, RECT left_occupied_px) const noexcept;
    [[nodiscard]] DeviceDockSide DockedSide() const noexcept { return docked_side_; }
    [[nodiscard]] size_t VisibleDeviceCount() const noexcept;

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
    void OnEscapePressed() noexcept override;
    void OnDeviceLostDetected() noexcept override;
    [[nodiscard]] bool PreferShadowFreeCorners() const noexcept override { return true; }
    HCURSOR ResolveCursor(float x_dip, float y_dip) const noexcept override;

private:
    struct SmoothPeakEntry {
        uint64_t hash  = 0;
        float    level = 0.0f;
    };

    struct DragDevSlider {
        bool         dragging     = false;
        std::wstring endpoint_id;
        RectF        slider_rect{};
    };

    struct OptimisticEndpoint {
        std::wstring endpoint_id;
        float        scalar           = -1.0f; // <0 means volume unchanged
        int8_t       muted            = -1;    // -1 unchanged, 0 unmuted, 1 muted
        uint32_t     drag_version     = 0;
        ULONGLONG    guard_until_tick = 0;
    };

    [[nodiscard]] RECT SolveDockRect(
        RECT            anchor_px,
        float           mon_dpi,
        const RECT*     left_occupied_px,
        DeviceDockSide& out_side,
        bool*           out_needs_clear_left) const noexcept;

    [[nodiscard]] float ReadAndSmoothPeak(uint64_t ep_hash, uint32_t peak_slot, float dt_sec) noexcept;
    [[nodiscard]] float EffectiveEndpointVol(const sr::audio::EndpointInfo& ep) const noexcept;
    [[nodiscard]] bool  EffectiveEndpointMuted(const sr::audio::EndpointInfo& ep) const noexcept;
    void DispatchSliderDrag(float x_dip) noexcept;

    sr::audio::AudioEngine*          engine_           = nullptr;
    DeviceVolumesCallbacks           cb_{};
    void*                            cb_ctx_           = nullptr;

    sr::audio::SnapshotPtr           snap_;
    sr::platform::MiniConfig         cfg_{};
    ThemePalette                     pal_{};
    DeviceDockSide                   docked_side_      = DeviceDockSide::Above;

    HitMap                           hits_;
    HitItem                          hover_item_{};
    bool                             has_hover_        = false;
    HitItem                          pressed_item_{};
    bool                             has_pressed_      = false;
    int32_t                          link_press_row_   = -1;

    float                            scroll_y_         = 0.0f;
    float                            content_h_        = 0.0f;
    RectF                            viewport_rc_{};
    bool                             scrollbar_drag_   = false;

    std::vector<std::wstring>        row_device_ids_;
    std::vector<SmoothPeakEntry>     smooth_peaks_;
    int64_t                          last_frame_qpc_   = 0;
    bool                             any_peak_nonzero_ = false;

    DragDevSlider                    drag_{};
    std::vector<OptimisticEndpoint>  optimistic_;
    uint32_t                         next_drag_ver_    = 1000;
};

} // namespace sr::ui
