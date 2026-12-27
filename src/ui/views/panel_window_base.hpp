#pragma once

#include "gfx/backdrop_dwm.hpp"
#include "gfx/gpu_context.hpp"
#include "gfx/panel_surface.hpp"
#include "sr_platform/win_raii.hpp"
#include "views/theme_tokens.hpp"

#include <cstdint>

namespace sr::ui {

// Common Win32 + DirectComposition borderless panel window base.
// Handles Per-Monitor DPI v2, Render-Before-Show, hover/leave, mouse/keyboard routing,
// and Activation Group coordinated click-outside dismiss.
class PanelWindowBase {
public:
    PanelWindowBase() noexcept = default;
    virtual ~PanelWindowBase() noexcept { DestroyPanelWindow(nullptr); }

    PanelWindowBase(const PanelWindowBase&) = delete;
    PanelWindowBase& operator=(const PanelWindowBase&) = delete;

    [[nodiscard]] bool EnsureCreated(
        HINSTANCE          hinst,
        HWND               tray_host_hwnd,
        UINT               dismiss_msg,
        const wchar_t*     class_name,
        GpuContext&        gpu,
        bool               dark_mode,
        BackdropPreference backdrop_pref,
        bool               high_contrast,
        int                opacity_percent = 50) noexcept;

    [[nodiscard]] bool EnsureSurface(GpuContext& gpu) noexcept;
    void ApplyThemeBackdrop(
        bool               dark_mode,
        BackdropPreference backdrop_pref,
        bool               high_contrast,
        int                opacity_percent = 50) noexcept;

    // Render-Before-Show protocol: positions hidden window, resizes surface, renders 1 full frame, then shows.
    void ShowAt(int x_px, int y_px, int w_px, int h_px, bool activate) noexcept;
    // Smooth GPU slide + scale + fade entrance animation (respects SPI_GETCLIENTAREAANIMATION).
    void ShowAnimated(
        int   x_px,
        int   y_px,
        int   w_px,
        int   h_px,
        float slide_dx_dip,
        float slide_dy_dip,
        float duration_ms,
        bool  activate) noexcept;
    bool StepEntranceAnimation() noexcept;
    void CancelEntranceAnimation() noexcept;
    void MoveResize(int x_px, int y_px, int w_px, int h_px) noexcept;
    void HidePanel() noexcept;

    void ReleaseSurface(GpuContext* gpu) noexcept;
    void DestroyPanelWindow(GpuContext* gpu) noexcept;

    [[nodiscard]] PresentResult RenderIfNeeded(bool force = false, bool sync_vblank = true) noexcept;
    void InvalidateRender() noexcept { dirty_ = true; }

    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] bool IsDirty() const noexcept { return dirty_; }
    [[nodiscard]] bool IsEntranceAnimating() const noexcept { return entrance_anim_.active; }
    [[nodiscard]] RECT RestingScreenRect() const noexcept;
    [[nodiscard]] float Dpi() const noexcept { return dpi_; }
    [[nodiscard]] float Scale() const noexcept { return dpi_ / 96.0f; }
    [[nodiscard]] float WidthDip() const noexcept { return static_cast<float>(width_px_) * 96.0f / dpi_; }
    [[nodiscard]] float HeightDip() const noexcept { return static_cast<float>(height_px_) * 96.0f / dpi_; }
    [[nodiscard]] int WidthPx() const noexcept { return width_px_; }
    [[nodiscard]] int HeightPx() const noexcept { return height_px_; }
    [[nodiscard]] int DipToPx(float dip) const noexcept;
    [[nodiscard]] float PxToDip(int px) const noexcept { return static_cast<float>(px) * 96.0f / dpi_; }
    [[nodiscard]] const BackdropState& Backdrop() const noexcept { return backdrop_; }
    [[nodiscard]] HANDLE WaitableHandle() const noexcept { return surface_.WaitableHandle(); }
    [[nodiscard]] virtual bool NeedsAnimation() const noexcept { return entrance_anim_.active; }

    // High-resolution QPC frame delta helper (avoids 15.6 ms GetTickCount64() quantization bugs).
    [[nodiscard]] static int64_t QueryQpcNow() noexcept;
    [[nodiscard]] static double  QueryQpcFreqMs() noexcept;
    [[nodiscard]] static float   StepFrameDeltaSec(int64_t& last_qpc) noexcept;

protected:
    virtual void OnRender(PanelSurface& surf, GpuContext& gpu) noexcept = 0;
    virtual void OnHidePanel() noexcept {}
    virtual void OnPointerMove(float x_dip, float y_dip, WPARAM keys) noexcept {}
    virtual void OnPointerLeave() noexcept {}
    virtual void OnCaptureLost() noexcept {}
    virtual void OnLButtonDown(float x_dip, float y_dip, WPARAM keys) noexcept {}
    virtual void OnLButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept {}
    virtual void OnRButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept {}
    virtual void OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM keys) noexcept {}
    virtual void OnKeyDown(WPARAM vk, LPARAM lparam) noexcept {}
    virtual void OnSysKeyDown(WPARAM vk, LPARAM lparam) noexcept {}
    virtual void OnSysChar(WPARAM ch, LPARAM lparam, bool& handled) noexcept {
        (void)ch; (void)lparam; handled = false;
    }
    virtual void OnDpiChanged(float new_dpi) noexcept {}
    virtual void OnCustomMessage(UINT msg, WPARAM wParam, LPARAM lParam, bool& handled, LRESULT& result) noexcept {
        (void)msg; (void)wParam; (void)lParam; handled = false; result = 0;
    }
    virtual void OnDeviceLostDetected() noexcept {}
    virtual void OnEscapePressed() noexcept {}
    [[nodiscard]] virtual bool PreferShadowFreeCorners() const noexcept { return false; }
    virtual HCURSOR ResolveCursor(float x_dip, float y_dip) const noexcept;

    [[nodiscard]] GpuContext* BoundGpu() const noexcept { return gpu_; }

    HWND          hwnd_           = nullptr;
    HWND          tray_host_hwnd_ = nullptr;
    UINT          dismiss_msg_    = 0;
    GpuContext*   gpu_            = nullptr;
    PanelSurface  surface_;
    BackdropState backdrop_{};
    float         dpi_            = 96.0f;
    int           width_px_       = 1;
    int           height_px_      = 1;
    bool          visible_        = false;
    bool          dirty_          = true;
    bool          tracking_mouse_ = false;
    float         last_mouse_x_   = -1.0f;
    float         last_mouse_y_   = -1.0f;

    struct EntranceAnimState {
        bool    active      = false;
        int64_t start_qpc   = 0;
        double  duration_ms = 185.0;
        int     target_x    = 0;
        int     target_y    = 0;
        int     start_dx    = 0;
        int     start_dy    = 0;
        int     last_x      = 0;
        int     last_y      = 0;
        float   pivot_x     = 0.0f;
        float   pivot_y     = 0.0f;
    };

    EntranceAnimState entrance_anim_{};

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
};

} // namespace sr::ui
