#include "gfx/panel_surface.hpp"

#include "sr_platform/ring_log.hpp"

#include <algorithm>
#include <cmath>

namespace sr::ui {

bool PanelSurface::Initialize(
    GpuContext& gpu,
    HWND        hwnd,
    uint32_t    width_px,
    uint32_t    height_px,
    float       dpi) noexcept {
    Destroy(gpu.DCompDevice());

    if (!gpu.IsReady() || hwnd == nullptr) {
        return false;
    }

    const uint32_t w = (width_px > 0u) ? width_px : 1u;
    const uint32_t h = (height_px > 0u) ? height_px : 1u;
    dpi_             = (dpi > 0.0f) ? dpi : 96.0f;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width              = w;
    desc.Height             = h;
    desc.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo             = FALSE;
    desc.SampleDesc.Count   = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount        = 2;
    desc.Scaling            = DXGI_SCALING_STRETCH;
    desc.SwapEffect         = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode          = DXGI_ALPHA_MODE_PREMULTIPLIED;
    desc.Flags              = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    HRESULT hr = gpu.DxgiFactory()->CreateSwapChainForComposition(
        gpu.D3dDevice(),
        &desc,
        nullptr,
        swap_chain_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        sr::platform::LogFmt(sr::platform::LogLevel::Error, "gfx", "CreateSwapChainForComposition failed: 0x%08lX", static_cast<unsigned long>(hr));
        Destroy(gpu.DCompDevice());
        return false;
    }

    if (SUCCEEDED(swap_chain_.As(swap_chain2_)) && swap_chain2_) {
        (void)swap_chain2_->SetMaximumFrameLatency(1);
        waitable_handle_.Reset(swap_chain2_->GetFrameLatencyWaitableObject());
    }

    hr = gpu.D2dDevice()->CreateDeviceContext(
        D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
        d2d_ctx_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    d2d_ctx_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    d2d_ctx_->SetUnitMode(D2D1_UNIT_MODE_DIPS);
    d2d_ctx_->SetDpi(dpi_, dpi_);

    reusable_brush_ = gpu.CreateSolidBrush(d2d_ctx_.Get());
    if (!reusable_brush_) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    if (!BindBackBufferBitmap(dpi_)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    hr = gpu.DCompDevice()->CreateTargetForHwnd(hwnd, TRUE, dcomp_target_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    hr = gpu.DCompDevice()->CreateVisual(dcomp_visual_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    hr = dcomp_visual_->SetContent(swap_chain_.Get());
    if (FAILED(hr)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    hr = dcomp_target_->SetRoot(dcomp_visual_.Get());
    if (FAILED(hr)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    hr = gpu.DCompDevice()->Commit();
    if (FAILED(hr)) {
        Destroy(gpu.DCompDevice());
        return false;
    }

    width_px_  = w;
    height_px_ = h;
    return true;
}

bool PanelSurface::BindBackBufferBitmap(float dpi) noexcept {
    if (!swap_chain_ || !d2d_ctx_) {
        return false;
    }

    sr::ComPtr<IDXGISurface> surface;
    HRESULT hr = swap_chain_->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(surface.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi,
        dpi);

    hr = d2d_ctx_->CreateBitmapFromDxgiSurface(surface.Get(), &props, target_bitmap_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        return false;
    }

    d2d_ctx_->SetTarget(target_bitmap_.Get());
    d2d_ctx_->SetDpi(dpi, dpi);
    return true;
}

bool PanelSurface::Resize(uint32_t width_px, uint32_t height_px, float dpi) noexcept {
    if (!swap_chain_ || !d2d_ctx_) {
        return false;
    }

    const uint32_t w = (width_px > 0u) ? width_px : 1u;
    const uint32_t h = (height_px > 0u) ? height_px : 1u;
    const float next_dpi = (dpi > 0.0f) ? dpi : 96.0f;

    if (w == width_px_ && h == height_px_ && next_dpi == dpi_ && target_bitmap_) {
        return true;
    }

    d2d_ctx_->SetTarget(nullptr);
    target_bitmap_.Reset();

    const HRESULT hr = swap_chain_->ResizeBuffers(
        2,
        w,
        h,
        DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (FAILED(hr)) {
        return false;
    }

    dpi_       = next_dpi;
    width_px_  = w;
    height_px_ = h;
    return BindBackBufferBitmap(dpi_);
}

ID2D1DeviceContext* PanelSurface::BeginFrame(float clear_r, float clear_g, float clear_b, float clear_a) noexcept {
    if (!d2d_ctx_ || !target_bitmap_) {
        return nullptr;
    }
    d2d_ctx_->BeginDraw();
    d2d_ctx_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2d_ctx_->Clear(D2D1::ColorF(clear_r, clear_g, clear_b, clear_a));
    return d2d_ctx_.Get();
}

PresentResult PanelSurface::EndAndPresent(bool sync_vblank) noexcept {
    if (!d2d_ctx_ || !swap_chain_) {
        return PresentResult::Failed;
    }

    const HRESULT end_hr = d2d_ctx_->EndDraw();
    if (end_hr == D2DERR_RECREATE_TARGET) {
        return PresentResult::DeviceLost;
    }
    if (FAILED(end_hr)) {
        return PresentResult::Failed;
    }

    const HRESULT pres_hr = swap_chain_->Present(sync_vblank ? 1u : 0u, 0u);
    if (pres_hr == DXGI_ERROR_DEVICE_REMOVED || pres_hr == DXGI_ERROR_DEVICE_RESET || pres_hr == D2DERR_RECREATE_TARGET) {
        return PresentResult::DeviceLost;
    }
    if (FAILED(pres_hr) && pres_hr != DXGI_STATUS_OCCLUDED) {
        return PresentResult::Failed;
    }
    return PresentResult::Ok;
}

ID2D1SolidColorBrush* PanelSurface::SolidBrush(D2D1_COLOR_F color) noexcept {
    if (!reusable_brush_) {
        return nullptr;
    }
    reusable_brush_->SetColor(color);
    return reusable_brush_.Get();
}

void PanelSurface::SetVisualPresentation(
    IDCompositionDesktopDevice* dcomp_device,
    float                       opacity,
    float                       scale,
    float                       pivot_x_px,
    float                       pivot_y_px) noexcept {
    if (!dcomp_device || !dcomp_visual_) {
        return;
    }

    const float clamped_op = std::clamp(opacity, 0.0f, 1.0f);
    const float clamped_sc = std::clamp(scale, 0.85f, 1.15f);
    const bool  is_identity = (clamped_op >= 0.999f) && (std::fabs(clamped_sc - 1.0f) <= 0.0005f);

    if (is_identity) {
        if (!visual_animated_) {
            return;
        }
        (void)dcomp_visual_->SetEffect(nullptr);
        (void)dcomp_visual_->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
        (void)dcomp_device->Commit();
        visual_animated_ = false;
        return;
    }

    if (!dcomp_effect_) {
        (void)dcomp_device->CreateEffectGroup(dcomp_effect_.ReleaseAndGetAddressOf());
    }
    if (!dcomp_scale_) {
        (void)dcomp_device->CreateScaleTransform(dcomp_scale_.ReleaseAndGetAddressOf());
    }

    if (dcomp_effect_) {
        (void)dcomp_effect_->SetOpacity(clamped_op);
        if (!visual_animated_) {
            (void)dcomp_visual_->SetEffect(dcomp_effect_.Get());
        }
    }
    if (dcomp_scale_) {
        (void)dcomp_scale_->SetCenterX(pivot_x_px);
        (void)dcomp_scale_->SetCenterY(pivot_y_px);
        (void)dcomp_scale_->SetScaleX(clamped_sc);
        (void)dcomp_scale_->SetScaleY(clamped_sc);
        if (!visual_animated_) {
            (void)dcomp_visual_->SetTransform(dcomp_scale_.Get());
        }
    }

    (void)dcomp_device->Commit();
    visual_animated_ = true;
}

void PanelSurface::Destroy(IDCompositionDesktopDevice* dcomp_device) noexcept {
    if (d2d_ctx_) {
        d2d_ctx_->SetTarget(nullptr);
    }
    target_bitmap_.Reset();
    reusable_brush_.Reset();
    d2d_ctx_.Reset();

    if (dcomp_visual_) {
        (void)dcomp_visual_->SetEffect(nullptr);
        (void)dcomp_visual_->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
        (void)dcomp_visual_->SetContent(nullptr);
    }
    if (dcomp_target_) {
        (void)dcomp_target_->SetRoot(nullptr);
    }
    if (dcomp_device != nullptr && (dcomp_visual_ || dcomp_target_)) {
        (void)dcomp_device->Commit();
    }

    dcomp_scale_.Reset();
    dcomp_effect_.Reset();
    dcomp_visual_.Reset();
    dcomp_target_.Reset();
    visual_animated_ = false;
    waitable_handle_.Reset();
    swap_chain2_.Reset();
    swap_chain_.Reset();

    width_px_  = 0;
    height_px_ = 0;
}

} // namespace sr::ui
