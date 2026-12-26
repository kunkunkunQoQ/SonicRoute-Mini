#pragma once

#include "gfx/gpu_context.hpp"
#include "sr_platform/com_ptr.hpp"
#include "sr_platform/win_raii.hpp"

#include <cstdint>

namespace sr::ui {

enum class PresentResult : uint8_t {
    Ok = 0,
    DeviceLost,
    Failed,
};

// Per-panel DirectComposition hardware swapchain + Direct2D device context.
// Uses DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL + FRAME_LATENCY_WAITABLE_OBJECT + max frame latency 1.
class PanelSurface {
public:
    PanelSurface() noexcept = default;
    ~PanelSurface() noexcept { Destroy(nullptr); }

    PanelSurface(const PanelSurface&) = delete;
    PanelSurface& operator=(const PanelSurface&) = delete;

    [[nodiscard]] bool Initialize(
        GpuContext& gpu,
        HWND        hwnd,
        uint32_t    width_px,
        uint32_t    height_px,
        float       dpi) noexcept;

    [[nodiscard]] bool Resize(uint32_t width_px, uint32_t height_px, float dpi) noexcept;

    [[nodiscard]] ID2D1DeviceContext* BeginFrame(float clear_r, float clear_g, float clear_b, float clear_a) noexcept;
    [[nodiscard]] PresentResult EndAndPresent(bool sync_vblank = true) noexcept;

    // Reusable solid color brush (zero per-frame allocations)
    [[nodiscard]] ID2D1SolidColorBrush* SolidBrush(D2D1_COLOR_F color) noexcept;

    // GPU-native DirectComposition opacity + scale override for smooth entrance animations.
    // Restores identity (nullptr effect/transform) automatically at opacity=1, scale=1 for zero idle overhead.
    void SetVisualPresentation(
        IDCompositionDesktopDevice* dcomp_device,
        float                       opacity,
        float                       scale,
        float                       pivot_x_px,
        float                       pivot_y_px) noexcept;

    void Destroy(IDCompositionDesktopDevice* dcomp_device) noexcept;

    [[nodiscard]] bool IsReady() const noexcept { return d2d_ctx_ && target_bitmap_ && swap_chain_; }
    [[nodiscard]] HANDLE WaitableHandle() const noexcept { return waitable_handle_.Get(); }
    [[nodiscard]] uint32_t WidthPx() const noexcept { return width_px_; }
    [[nodiscard]] uint32_t HeightPx() const noexcept { return height_px_; }
    [[nodiscard]] float Dpi() const noexcept { return dpi_; }
    [[nodiscard]] ID2D1DeviceContext* Context() const noexcept { return d2d_ctx_.Get(); }

private:
    bool BindBackBufferBitmap(float dpi) noexcept;

    uint32_t                             width_px_  = 0;
    uint32_t                             height_px_ = 0;
    float                                dpi_       = 96.0f;

    sr::ComPtr<IDXGISwapChain1>          swap_chain_;
    sr::ComPtr<IDXGISwapChain2>          swap_chain2_;
    sr::platform::UniqueHandle           waitable_handle_;
    sr::ComPtr<ID2D1DeviceContext>       d2d_ctx_;
    sr::ComPtr<ID2D1Bitmap1>             target_bitmap_;
    sr::ComPtr<ID2D1SolidColorBrush>     reusable_brush_;
    sr::ComPtr<IDCompositionTarget>          dcomp_target_;
    sr::ComPtr<IDCompositionVisual2>         dcomp_visual_;
    sr::ComPtr<IDCompositionEffectGroup>     dcomp_effect_;
    sr::ComPtr<IDCompositionScaleTransform>  dcomp_scale_;
    bool                                     visual_animated_ = false;
};

} // namespace sr::ui
