#pragma once

#include "sr_platform/com_ptr.hpp"
#include "sr_platform/win_raii.hpp"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_3.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace sr::ui {

enum class IconGlyph : uint8_t {
    Speaker = 0,
    SpeakerMuted,
    Headphones,
    Mic,
    MicMuted,
    ChevronDown,
    ChevronUp,
    ChevronRight,
    Pin,
    Close,
    Sliders,
    Eye,
    EyeOff,
    Edit,
    Refresh,
    Check,
    Settings,
    Position,
    Palette,
    Folder,
    Power,
    AppFallback,
    Count,
};

// Delay-loaded D3D11 + DXGI + Direct2D + DirectWrite + DirectComposition graphics context.
// NEVER instantiated during cold start; torn down completely at T+20s VRAM reclamation.
class GpuContext {
public:
    GpuContext() noexcept = default;
    ~GpuContext() noexcept { Shutdown(); }

    GpuContext(const GpuContext&) = delete;
    GpuContext& operator=(const GpuContext&) = delete;

    [[nodiscard]] bool Initialize(bool force_warp = false) noexcept;
    void Trim() noexcept;
    void Shutdown() noexcept;

    [[nodiscard]] bool IsReady() const noexcept { return ready_; }
    [[nodiscard]] bool IsWarp() const noexcept { return is_warp_; }

    [[nodiscard]] ID3D11Device*               D3dDevice() const noexcept { return d3d_device_.Get(); }
    [[nodiscard]] ID3D11DeviceContext*        D3dContext() const noexcept { return d3d_context_.Get(); }
    [[nodiscard]] IDXGIDevice3*               DxgiDevice() const noexcept { return dxgi_device3_.Get(); }
    [[nodiscard]] IDXGIFactory2*              DxgiFactory() const noexcept { return dxgi_factory_.Get(); }
    [[nodiscard]] ID2D1Factory1*              D2dFactory() const noexcept { return d2d_factory_.Get(); }
    [[nodiscard]] ID2D1Device*                D2dDevice() const noexcept { return d2d_device_.Get(); }
    [[nodiscard]] IDWriteFactory*             DWriteFactory() const noexcept { return dwrite_factory_.Get(); }
    [[nodiscard]] IDCompositionDesktopDevice* DCompDevice() const noexcept { return dcomp_device_.Get(); }
    [[nodiscard]] ID2D1StrokeStyle*           RoundStrokeStyle() const noexcept { return round_stroke_.Get(); }

    // LRU-cached DirectWrite text formats (cap 32)
    [[nodiscard]] IDWriteTextFormat* GetTextFormat(
        float                      size_dip,
        DWRITE_FONT_WEIGHT         weight     = DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT      align      = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT para_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        bool                       ellipsis   = true) noexcept;

    // Exact DirectWrite single-line width measurement in DIPs (matches Segoe UI + CJK fallback metrics)
    [[nodiscard]] float MeasureTextWidthDip(
        std::wstring_view  text,
        float              size_dip,
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL) noexcept;

    // Verbatim UiIcons.cs vector glyphs normalized to 24x24 DIP viewbox
    [[nodiscard]] ID2D1PathGeometry* GetGlyph(IconGlyph glyph) const noexcept;

    // Convenience helper to create a reusable brush for a device context
    [[nodiscard]] sr::ComPtr<ID2D1SolidColorBrush> CreateSolidBrush(
        ID2D1DeviceContext* ctx,
        D2D1_COLOR_F        color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)) const noexcept;

private:
    struct TextFormatKey {
        uint16_t size_half_dip = 26;
        uint16_t weight        = 400;
        uint8_t  align         = 0;
        uint8_t  para_align    = 0;
        uint8_t  ellipsis      = 1;
        uint8_t  lang_tag      = 0;

        bool operator==(const TextFormatKey&) const noexcept = default;
    };

    struct TextFormatEntry {
        TextFormatKey                  key{};
        uint64_t                       last_used = 0;
        sr::ComPtr<IDWriteTextFormat>  format;
    };

    void BuildGlyphGeometries() noexcept;

    bool                                  ready_     = false;
    bool                                  is_warp_   = false;
    uint64_t                              lru_clock_ = 0;

    sr::ComPtr<ID3D11Device>              d3d_device_;
    sr::ComPtr<ID3D11DeviceContext>       d3d_context_;
    sr::ComPtr<IDXGIDevice3>              dxgi_device3_;
    sr::ComPtr<IDXGIFactory2>             dxgi_factory_;
    sr::ComPtr<ID2D1Factory1>             d2d_factory_;
    sr::ComPtr<ID2D1Device>               d2d_device_;
    sr::ComPtr<IDWriteFactory>            dwrite_factory_;
    sr::ComPtr<IDCompositionDesktopDevice> dcomp_device_;
    sr::ComPtr<ID2D1StrokeStyle>          round_stroke_;

    std::vector<TextFormatEntry>          text_format_cache_;
    sr::ComPtr<ID2D1PathGeometry>         glyphs_[static_cast<size_t>(IconGlyph::Count)];
};

} // namespace sr::ui
