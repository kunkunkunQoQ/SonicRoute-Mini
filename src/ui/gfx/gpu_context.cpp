#include "gfx/gpu_context.hpp"

#include "sr_platform/i18n.hpp"
#include "sr_platform/ring_log.hpp"

#include <cmath>
#include <cstdlib>

namespace sr::ui {

namespace {

constexpr size_t kMaxTextFormatCache = 32u;

void SkipSep(const char*& p) noexcept {
    while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
}

bool ReadFloat(const char*& p, float& out) noexcept {
    SkipSep(p);
    if (*p == '\0') return false;
    char* end = nullptr;
    out = std::strtof(p, &end);
    if (end == p) return false;
    p = end;
    return true;
}

// Compact SVG path parser supporting M, L, H, V, Q, A, Z for verbatim UiIcons.cs 24x24 viewbox geometry
sr::ComPtr<ID2D1PathGeometry> ParseSvgPath24(ID2D1Factory1* factory, const char* d) noexcept {
    sr::ComPtr<ID2D1PathGeometry> geo;
    if (!factory || !d || !*d) return geo;
    if (FAILED(factory->CreatePathGeometry(geo.ReleaseAndGetAddressOf()))) return {};

    sr::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(sink.ReleaseAndGetAddressOf()))) return {};

    const char* p = d;
    char cmd = 0;
    bool in_figure = false;
    float cx = 0.0f, cy = 0.0f;
    float sx = 0.0f, sy = 0.0f;

    auto close_open = [&](bool closed) noexcept {
        if (in_figure) {
            sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
            in_figure = false;
        }
    };

    while (*p != '\0') {
        SkipSep(p);
        if (*p == '\0') break;

        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) {
            cmd = *p++;
        }

        if (cmd == 'M') {
            float x = 0.0f, y = 0.0f;
            if (!ReadFloat(p, x) || !ReadFloat(p, y)) break;
            close_open(false);
            sink->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_HOLLOW);
            in_figure = true;
            cx = sx = x;
            cy = sy = y;
            cmd = 'L'; // Subsequent coordinate pairs are implicit L
        } else if (cmd == 'L') {
            float x = 0.0f, y = 0.0f;
            if (!ReadFloat(p, x) || !ReadFloat(p, y)) break;
            if (!in_figure) {
                sink->BeginFigure(D2D1::Point2F(cx, cy), D2D1_FIGURE_BEGIN_HOLLOW);
                in_figure = true;
            }
            sink->AddLine(D2D1::Point2F(x, y));
            cx = x;
            cy = y;
        } else if (cmd == 'H') {
            float x = 0.0f;
            if (!ReadFloat(p, x)) break;
            sink->AddLine(D2D1::Point2F(x, cy));
            cx = x;
        } else if (cmd == 'V') {
            float y = 0.0f;
            if (!ReadFloat(p, y)) break;
            sink->AddLine(D2D1::Point2F(cx, y));
            cy = y;
        } else if (cmd == 'Q') {
            float qx = 0.0f, qy = 0.0f, x = 0.0f, y = 0.0f;
            if (!ReadFloat(p, qx) || !ReadFloat(p, qy) || !ReadFloat(p, x) || !ReadFloat(p, y)) break;
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(qx, qy), D2D1::Point2F(x, y)));
            cx = x;
            cy = y;
        } else if (cmd == 'A') {
            float rx = 0.0f, ry = 0.0f, rot = 0.0f, large_f = 0.0f, sweep_f = 0.0f, x = 0.0f, y = 0.0f;
            if (!ReadFloat(p, rx) || !ReadFloat(p, ry) || !ReadFloat(p, rot) ||
                !ReadFloat(p, large_f) || !ReadFloat(p, sweep_f) || !ReadFloat(p, x) || !ReadFloat(p, y)) {
                break;
            }
            D2D1_ARC_SEGMENT arc{};
            arc.point          = D2D1::Point2F(x, y);
            arc.size           = D2D1::SizeF(rx, ry);
            arc.rotationAngle  = rot;
            arc.arcSize        = (large_f > 0.5f) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
            arc.sweepDirection = (sweep_f > 0.5f) ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE;
            sink->AddArc(arc);
            cx = x;
            cy = y;
        } else if (cmd == 'Z' || cmd == 'z') {
            close_open(true);
            cx = sx;
            cy = sy;
            cmd = 0;
        } else {
            ++p;
        }
    }

    close_open(false);
    if (FAILED(sink->Close())) {
        return {};
    }
    return geo;
}

} // namespace

bool GpuContext::Initialize(bool force_warp) noexcept {
    Shutdown();

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = E_FAIL;

    if (!force_warp) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            d3d_device_.ReleaseAndGetAddressOf(),
            nullptr,
            d3d_context_.ReleaseAndGetAddressOf());
        if (SUCCEEDED(hr)) {
            is_warp_ = false;
        }
    }

    if (FAILED(hr)) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            d3d_device_.ReleaseAndGetAddressOf(),
            nullptr,
            d3d_context_.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            sr::platform::LogFmt(sr::platform::LogLevel::Error, "gfx", "D3D11CreateDevice failed: 0x%08lX", static_cast<unsigned long>(hr));
            Shutdown();
            return false;
        }
        is_warp_ = true;
    }

    hr = d3d_device_.As(dxgi_device3_);
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    sr::ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device3_->GetAdapter(adapter.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !adapter) {
        Shutdown();
        return false;
    }

    hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(dxgi_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    D2D1_FACTORY_OPTIONS d2d_opts{};
    hr = ::D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory1),
        &d2d_opts,
        reinterpret_cast<void**>(d2d_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    // Round cap & round join stroke style matching original SonicRoute UiIcons (stroke 1.8 round)
    const D2D1_STROKE_STYLE_PROPERTIES stroke_props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND,
        10.0f,
        D2D1_DASH_STYLE_SOLID,
        0.0f);
    (void)d2d_factory_->CreateStrokeStyle(&stroke_props, nullptr, 0, round_stroke_.ReleaseAndGetAddressOf());

    hr = d2d_factory_->CreateDevice(dxgi_device3_.Get(), d2d_device_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    hr = ::DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    hr = ::DCompositionCreateDevice2(
        d2d_device_.Get(),
        __uuidof(IDCompositionDesktopDevice),
        reinterpret_cast<void**>(dcomp_device_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        Shutdown();
        return false;
    }

    BuildGlyphGeometries();
    text_format_cache_.reserve(kMaxTextFormatCache);
    ready_ = true;

    sr::platform::LogFmt(sr::platform::LogLevel::Info, "gfx", "GpuContext initialized (warp=%d)", is_warp_ ? 1 : 0);
    return true;
}

void GpuContext::Trim() noexcept {
    if (d3d_context_) {
        d3d_context_->ClearState();
        d3d_context_->Flush();
    }
    if (dxgi_device3_) {
        dxgi_device3_->Trim();
    }
}

void GpuContext::Shutdown() noexcept {
    ready_ = false;

    for (auto& g : glyphs_) {
        g.Reset();
    }
    round_stroke_.Reset();
    text_format_cache_.clear();
    text_format_cache_.shrink_to_fit();

    if (dcomp_device_) {
        (void)dcomp_device_->Commit();
        dcomp_device_.Reset();
    }
    dwrite_factory_.Reset();
    d2d_device_.Reset();
    d2d_factory_.Reset();
    dxgi_factory_.Reset();

    if (d3d_context_) {
        d3d_context_->ClearState();
        d3d_context_->Flush();
    }
    if (dxgi_device3_) {
        dxgi_device3_->Trim();
        dxgi_device3_.Reset();
    }
    d3d_context_.Reset();
    d3d_device_.Reset();
    is_warp_ = false;
}

IDWriteTextFormat* GpuContext::GetTextFormat(
    float                      size_dip,
    DWRITE_FONT_WEIGHT         weight,
    DWRITE_TEXT_ALIGNMENT      align,
    DWRITE_PARAGRAPH_ALIGNMENT para_align,
    bool                       ellipsis) noexcept {
    if (!dwrite_factory_) {
        return nullptr;
    }

    const auto lang = sr::platform::GetActiveLanguage();
    TextFormatKey key{};
    key.size_half_dip = static_cast<uint16_t>(std::lround(size_dip * 2.0f));
    key.weight        = static_cast<uint16_t>(weight);
    key.align         = static_cast<uint8_t>(align);
    key.para_align    = static_cast<uint8_t>(para_align);
    key.ellipsis      = ellipsis ? 1u : 0u;
    key.lang_tag      = static_cast<uint8_t>(lang);

    ++lru_clock_;
    for (auto& entry : text_format_cache_) {
        if (entry.key == key) {
            entry.last_used = lru_clock_;
            return entry.format.Get();
        }
    }

    // Exact original SonicRoute font family ("Segoe UI" with automatic DWrite CJK fallback)
    const wchar_t* locale = (lang == sr::platform::Language::ZhCn) ? L"zh-CN" : L"en-US";
    sr::ComPtr<IDWriteTextFormat> fmt;
    const HRESULT hr = dwrite_factory_->CreateTextFormat(
        L"Segoe UI",
        nullptr,
        weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        static_cast<float>(key.size_half_dip) * 0.5f,
        locale,
        fmt.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !fmt) {
        return nullptr;
    }

    (void)fmt->SetTextAlignment(align);
    (void)fmt->SetParagraphAlignment(para_align);
    (void)fmt->SetWordWrapping(ellipsis ? DWRITE_WORD_WRAPPING_NO_WRAP : DWRITE_WORD_WRAPPING_WRAP);

    if (ellipsis) {
        DWRITE_TRIMMING trim{};
        trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        sr::ComPtr<IDWriteInlineObject> sign;
        (void)dwrite_factory_->CreateEllipsisTrimmingSign(fmt.Get(), sign.ReleaseAndGetAddressOf());
        (void)fmt->SetTrimming(&trim, sign.Get());
    }

    if (text_format_cache_.size() >= kMaxTextFormatCache) {
        size_t victim = 0;
        for (size_t i = 1; i < text_format_cache_.size(); ++i) {
            if (text_format_cache_[i].last_used < text_format_cache_[victim].last_used) {
                victim = i;
            }
        }
        text_format_cache_[victim] = TextFormatEntry{ key, lru_clock_, fmt };
        return text_format_cache_[victim].format.Get();
    }

    text_format_cache_.push_back(TextFormatEntry{ key, lru_clock_, fmt });
    return text_format_cache_.back().format.Get();
}

float GpuContext::MeasureTextWidthDip(
    std::wstring_view  text,
    float              size_dip,
    DWRITE_FONT_WEIGHT weight) noexcept {
    if (text.empty()) {
        return 0.0f;
    }
    if (!dwrite_factory_) {
        float est = 0.0f;
        const float sc = size_dip / 12.0f;
        for (wchar_t c : text) {
            est += ((c > 0x00FF) ? 12.6f : 7.0f) * sc;
        }
        return est;
    }

    IDWriteTextFormat* fmt = GetTextFormat(
        size_dip,
        weight,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        false);
    if (!fmt) {
        return 0.0f;
    }

    sr::ComPtr<IDWriteTextLayout> layout;
    const HRESULT hr = dwrite_factory_->CreateTextLayout(
        text.data(),
        static_cast<UINT32>(text.size()),
        fmt,
        4096.0f,
        64.0f,
        layout.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !layout) {
        return 0.0f;
    }

    DWRITE_TEXT_METRICS m{};
    if (FAILED(layout->GetMetrics(&m))) {
        return 0.0f;
    }
    return std::max(m.width, m.widthIncludingTrailingWhitespace);
}

ID2D1PathGeometry* GpuContext::GetGlyph(IconGlyph glyph) const noexcept {
    const auto idx = static_cast<size_t>(glyph);
    if (idx >= static_cast<size_t>(IconGlyph::Count)) {
        return nullptr;
    }
    return glyphs_[idx].Get();
}

sr::ComPtr<ID2D1SolidColorBrush> GpuContext::CreateSolidBrush(
    ID2D1DeviceContext* ctx,
    D2D1_COLOR_F        color) const noexcept {
    sr::ComPtr<ID2D1SolidColorBrush> brush;
    if (ctx != nullptr) {
        (void)ctx->CreateSolidColorBrush(color, brush.ReleaseAndGetAddressOf());
    }
    return brush;
}

void GpuContext::BuildGlyphGeometries() noexcept {
    if (!d2d_factory_) return;

    auto set = [&](IconGlyph g, const char* path_data) {
        glyphs_[static_cast<size_t>(g)] = ParseSvgPath24(d2d_factory_.Get(), path_data);
    };

    // Verbatim 24x24 paths from SonicRoute Product/Ui/UiIcons.cs
    set(IconGlyph::Speaker,      "M3,9 L7,9 L13,4 L13,20 L7,15 L3,15 Z M17,8 Q21,12 17,16 M20,5 Q26,12 20,19");
    set(IconGlyph::SpeakerMuted, "M3,9 L7,9 L13,4 L13,20 L7,15 L3,15 Z M17,9 L23,15 M23,9 L17,15");
    set(IconGlyph::Headphones,   "M3,13 L3,10 A9,9 0 0 1 21,10 L21,13 M3,12 L6,12 L6,21 L3,21 Z M18,12 L21,12 L21,21 L18,21 Z");
    set(IconGlyph::Mic,          "M8,5 A4,4 0 0 1 16,5 L16,12 A4,4 0 0 1 8,12 Z M5,10 L5,12 A7,7 0 0 0 19,12 L19,10 M12,19 L12,23 M8,23 L16,23");
    set(IconGlyph::MicMuted,     "M8,5 A4,4 0 0 1 16,5 L16,12 A4,4 0 0 1 8,12 Z M5,10 L5,12 A7,7 0 0 0 19,12 L19,10 M12,19 L12,23 M8,23 L16,23 M3,3 L21,21");
    set(IconGlyph::ChevronDown,  "M5,9 L12,16 L19,9");
    set(IconGlyph::ChevronUp,    "M5,15 L12,8 L19,15");
    set(IconGlyph::ChevronRight, "M9,5 L16,12 L9,19");
    set(IconGlyph::Pin,          "M8,2 L16,2 L15,8 L19,12 L19,14 L13,14 L12,23 L11,14 L5,14 L5,12 L9,8 Z");
    set(IconGlyph::Close,        "M5,5 L19,19 M19,5 L5,19");
    set(IconGlyph::Sliders,      "M3,6 L21,6 M3,12 L21,12 M3,18 L21,18 M8,3 L8,9 M16,9 L16,15 M10,15 L10,21");
    set(IconGlyph::Eye,          "M2,12 Q12,3 22,12 Q12,21 2,12 Z M12,9 A3,3 0 1 0 12,15 A3,3 0 1 0 12,9");
    set(IconGlyph::EyeOff,       "M2,12 Q12,3 22,12 Q12,21 2,12 Z M3,3 L21,21");
    set(IconGlyph::Edit,         "M4,16 L16,4 Q18,2 20,4 Q22,6 20,8 L8,20 L3,21 Z M14,6 L18,10");
    set(IconGlyph::Refresh,      "M4,11 A8,8 0 1 1 6.5,17.5 M4,5 L4,11 L10,11");
    set(IconGlyph::Check,        "M4,12 L9.5,17.5 L20,6.5");
    set(IconGlyph::Settings,     "M9,3 L15,3 L16,6 L19,7 L22,10 L20,13 L20,17 L16,19 L14,22 L10,22 L8,19 L4,17 L4,13 L2,10 L5,7 L8,6 Z M12,8 A4,4 0 1 0 12,16 A4,4 0 1 0 12,8");
    set(IconGlyph::Position,     "M12,1 L12,5 M12,19 L12,23 M1,12 L5,12 M19,12 L23,12 M12,4 A8,8 0 1 0 12,20 A8,8 0 1 0 12,4 M12,9 A3,3 0 1 0 12,15 A3,3 0 1 0 12,9");
    set(IconGlyph::Palette,      "M12,2 A10,10 0 1 0 12,22 Q16,22 14,18 Q12,15 17,15 Q23,15 22,10 Q21,2 12,2 Z M7,7 L7.1,7 M12,5 L12.1,5 M17,8 L17.1,8 M6,12 L6.1,12");
    set(IconGlyph::Folder,       "M3,6 L9,6 L11,8 L21,8 L21,19 L3,19 Z");
    set(IconGlyph::Power,        "M12,3 L12,11 M7.1,6.2 A7.8,7.8 0 1 0 16.9,6.2");
    set(IconGlyph::AppFallback,  "M3,3 L21,3 L21,21 L3,21 Z M3,8 L21,8 M7,5.5 L7.2,5.5 M11,5.5 L11.2,5.5");
}

} // namespace sr::ui
