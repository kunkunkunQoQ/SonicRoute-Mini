#include "views/ui_toolkit.hpp"

#include <algorithm>
#include <cmath>

namespace sr::ui {

void DrawRoundedSurface(
    PanelSurface& surf,
    RectF         rect,
    float         radius,
    UiColor       fill,
    UiColor       border_color,
    float         border_width) noexcept {
    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx || rect.w <= 0.0f || rect.h <= 0.0f) return;

    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect.ToD2D(), radius, radius);
    if (fill.a > 0.001f) {
        if (auto* b = surf.SolidBrush(ToD2DColor(fill))) {
            ctx->FillRoundedRectangle(rr, b);
        }
    }
    if (border_color.a > 0.001f && border_width > 0.0f) {
        const RectF inset = rect.Inset(border_width * 0.5f, border_width * 0.5f);
        const D2D1_ROUNDED_RECT br = D2D1::RoundedRect(inset.ToD2D(), radius, radius);
        if (auto* b = surf.SolidBrush(ToD2DColor(border_color))) {
            ctx->DrawRoundedRectangle(br, b, border_width);
        }
    }
}

void DrawFocusRing(PanelSurface& surf, const ThemePalette& pal, RectF rect, float radius) noexcept {
    DrawRoundedSurface(surf, rect, radius, UiColor{ 0, 0, 0, 0 }, pal.accent, 1.25f);
}

void DrawVectorIcon(
    PanelSurface& surf,
    GpuContext&   gpu,
    RectF         rect,
    IconGlyph     glyph,
    UiColor       color,
    float         stroke_width,
    float         rotate_deg) noexcept {
    ID2D1DeviceContext* ctx = surf.Context();
    ID2D1PathGeometry*  geo = gpu.GetGlyph(glyph);
    if (!ctx || !geo || rect.w <= 0.0f || rect.h <= 0.0f) return;

    auto* brush = surf.SolidBrush(ToD2DColor(color));
    if (!brush) return;

    // Verbatim UiIcons 24x24 viewbox with round cap/join stroke style
    const float sz    = std::min(rect.w, rect.h);
    const float scale = sz / 24.0f;
    const float ox    = rect.x + (rect.w - sz) * 0.5f;
    const float oy    = rect.y + (rect.h - sz) * 0.5f;

    D2D1_MATRIX_3X2_F prev{};
    ctx->GetTransform(&prev);

    D2D1_MATRIX_3X2_F xform = D2D1::Matrix3x2F::Scale(scale, scale)
                            * D2D1::Matrix3x2F::Translation(ox, oy);
    if (std::abs(rotate_deg) > 0.01f) {
        xform = D2D1::Matrix3x2F::Rotation(rotate_deg, D2D1::Point2F(12.0f, 12.0f)) * xform;
    }
    ctx->SetTransform(xform * prev);

    // Stroke width specified in 24x24 viewbox units (verbatim 1.8 round from UiIcons.cs)
    ctx->DrawGeometry(geo, brush, stroke_width, gpu.RoundStrokeStyle());
    ctx->SetTransform(prev);
}

void DrawTextEllipsis(
    PanelSurface&              surf,
    GpuContext&                gpu,
    RectF                      rect,
    std::wstring_view          text,
    UiColor                    color,
    float                      size_dip,
    DWRITE_FONT_WEIGHT         weight,
    DWRITE_TEXT_ALIGNMENT      align,
    DWRITE_PARAGRAPH_ALIGNMENT para_align,
    bool                       ellipsis) noexcept {
    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx || text.empty() || rect.w <= 1.0f || rect.h <= 1.0f) return;

    IDWriteTextFormat* fmt = gpu.GetTextFormat(size_dip, weight, align, para_align, ellipsis);
    auto* brush = surf.SolidBrush(ToD2DColor(color));
    if (!fmt || !brush) return;

    ctx->DrawTextW(
        text.data(),
        static_cast<UINT32>(text.size()),
        fmt,
        rect.ToD2D(),
        brush,
        D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void DrawSecondaryButton(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    std::wstring_view   text,
    IconGlyph           icon,
    bool                active,
    bool                hovered,
    bool                pressed,
    bool                danger,
    bool                enabled,
    float               radius,
    float               font_size) noexcept {
    UiColor bg = active ? pal.nav_selected
               : !enabled ? pal.surface_bg
               : pressed ? pal.nav_hover
               : hovered ? pal.surface_alt
               : pal.surface_bg;

    UiColor hover_bd = danger ? pal.danger : pal.accent;
    UiColor bd = active ? pal.accent
               : (enabled && (hovered || pressed)) ? hover_bd
               : pal.border;

    UiColor fg = !enabled ? pal.text_secondary.WithAlphaFraction(0.5f)
               : danger ? pal.danger
               : active ? (pal.dark ? pal.text_primary : pal.accent)
               : pal.text_primary;

    DrawRoundedSurface(surf, rect, radius, bg, bd, 1.0f);

    if (icon != IconGlyph::Count) {
        const float icon_sz = std::min(14.0f, std::max(10.0f, rect.h - 11.0f));
        if (text.empty()) {
            DrawVectorIcon(
                surf,
                gpu,
                RectF{ rect.CenterX() - icon_sz * 0.5f, rect.CenterY() - icon_sz * 0.5f, icon_sz, icon_sz },
                icon,
                fg,
                1.8f);
            return;
        }
        const DWRITE_FONT_WEIGHT weight = active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        constexpr float gap = 5.0f;
        constexpr float pad = 7.0f;
        const float text_w  = std::ceil(MeasureTextWidthDip(gpu, text, font_size, weight));
        const float max_tw  = std::max(1.0f, rect.w - pad * 2.0f - icon_sz - gap);
        const float draw_tw = std::min(text_w, max_tw);
        const float total   = icon_sz + gap + draw_tw;
        const float sx      = (total + pad * 2.0f <= rect.w)
            ? (rect.CenterX() - total * 0.5f)
            : (rect.x + pad);
        DrawVectorIcon(
            surf,
            gpu,
            RectF{ sx, rect.CenterY() - icon_sz * 0.5f, icon_sz, icon_sz },
            icon,
            fg,
            1.8f);
        const float tx = sx + icon_sz + gap;
        DrawTextEllipsis(
            surf,
            gpu,
            RectF{ tx, rect.y, std::max(1.0f, rect.Right() - pad + 1.0f - tx), rect.h },
            text,
            fg,
            font_size,
            weight,
            DWRITE_TEXT_ALIGNMENT_LEADING);
        return;
    }

    if (!text.empty()) {
        DrawTextEllipsis(
            surf,
            gpu,
            rect.Inset(6.0f, 0.0f),
            text,
            fg,
            font_size,
            active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void DrawGhostIconButton(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    IconGlyph           glyph,
    UiColor             icon_color,
    bool                hovered,
    bool                pressed,
    bool                active_bg,
    float               radius,
    float               icon_sz) noexcept {
    if (active_bg) {
        DrawRoundedSurface(surf, rect, radius, pal.nav_selected);
    } else if (pressed) {
        DrawRoundedSurface(surf, rect, radius, pal.nav_selected);
    } else if (hovered) {
        DrawRoundedSurface(surf, rect, radius, pal.nav_hover);
    }

    DrawVectorIcon(
        surf,
        gpu,
        RectF{ rect.CenterX() - icon_sz * 0.5f, rect.CenterY() - icon_sz * 0.5f, icon_sz, icon_sz },
        glyph,
        icon_color,
        1.8f);
}

void DrawMuteIconButton(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    IconGlyph           glyph,
    bool                muted,
    bool                hovered,
    bool                pressed,
    float               icon_sz,
    float               radius) noexcept {
    const UiColor ink = muted ? (pal.dark ? pal.text_primary : pal.accent) : (hovered ? pal.text_primary : pal.text_secondary);
    DrawGhostIconButton(surf, gpu, pal, rect, glyph, ink, hovered, pressed, muted, radius, icon_sz);
}

void DrawToggleSwitch(
    PanelSurface&       surf,
    const ThemePalette& pal,
    RectF               rect,
    bool                checked,
    bool                hovered,
    bool                enabled) noexcept {
    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx) return;

    // Exact AutomationSwitch geometry: 34x20 track, r=10, 16px (r=8) OnAccent thumb
    const float w = 34.0f;
    const float h = 20.0f;
    const RectF track{
        rect.CenterX() - w * 0.5f,
        rect.CenterY() - h * 0.5f,
        w,
        h
    };

    UiColor track_col = checked ? pal.accent : pal.slider_bg;
    if (hovered && enabled) track_col = track_col.WithAlphaFraction(0.85f);
    if (!enabled)           track_col = track_col.WithAlphaFraction(0.45f);
    DrawRoundedSurface(surf, track, 10.0f, track_col);

    const float cx = track.x + (checked ? (w - 10.0f) : 10.0f);
    const UiColor thumb_col = pal.on_accent.WithAlphaFraction(!enabled ? 0.45f : (hovered ? 0.85f : 1.0f));
    if (auto* b = surf.SolidBrush(ToD2DColor(thumb_col))) {
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, track.CenterY()), 8.0f, 8.0f), b);
    }
}

void DrawVolumeSlider(
    PanelSurface&       surf,
    const ThemePalette& pal,
    RectF               rect,
    float               value,
    float               peak,
    bool                muted,
    bool                show_peak,
    bool                hovered,
    bool                dragging,
    bool                compact,
    bool                enabled) noexcept {
    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx || rect.w <= 12.0f) return;

    const bool outlined_thumb = !compact;
    const float inset = outlined_thumb ? 14.0f : 7.0f;
    const RectF track{
        rect.x + inset,
        rect.CenterY() - 2.0f,
        std::max(1.0f, rect.w - inset * 2.0f),
        4.0f
    };
    const float r = 2.0f;
    DrawRoundedSurface(surf, track, r, pal.slider_bg);

    const float v      = std::clamp(value, 0.0f, 1.0f);
    const float fill_w = track.w * v;
    if (fill_w > 0.5f) {
        const UiColor fill_col = !enabled ? pal.accent_disabled
            : muted ? pal.accent_inverse.WithAlphaFraction(0.55f)
            : pal.accent;
        DrawRoundedSurface(surf, RectF{ track.x, track.y, fill_w, track.h }, r, fill_col);
    }

    // Verbatim UiPrimitives.DrawSlider embedded peak bar inside active fill
    if (show_peak && enabled && !muted && peak > 0.01f && fill_w > 0.5f) {
        const float peak_w = fill_w * std::clamp(peak, 0.0f, 1.0f);
        if (peak_w > 0.5f) {
            DrawRoundedSurface(surf, RectF{ track.x, track.y, peak_w, track.h }, r, pal.accent_peak);
        }
    }

    const float thumb_x = track.x + fill_w;
    const float cy      = rect.CenterY();
    const bool  hot     = enabled && (hovered || dragging);
    UiColor thumb_col   = !enabled ? pal.accent_disabled : (muted ? pal.accent_inverse : pal.accent);

    if (outlined_thumb) {
        // Exact App.xaml master slider thumb: 2-layer soft shadow + 17 DIP SurfaceBg halo + 13 DIP Accent core
        if (auto* b = surf.SolidBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 22.0f / 255.0f))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy + 1.0f), 10.0f, 10.0f), b);
        }
        if (auto* b = surf.SolidBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 32.0f / 255.0f))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy + 1.0f), 9.0f, 9.0f), b);
        }
        if (auto* b = surf.SolidBrush(ToD2DColor(pal.surface_bg))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy), 8.5f, 8.5f), b);
        }
        if (hot && !muted) {
            thumb_col = dragging ? pal.accent_pressed : pal.accent_hover;
        }
        if (auto* b = surf.SolidBrush(ToD2DColor(thumb_col))) {
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy), 6.5f, 6.5f), b);
        }
        return;
    }

    // Compact row slider thumb: 7 DIP normal -> 8 DIP hover/drag
    const float rad = hot ? 8.0f : 7.0f;
    if (auto* b = surf.SolidBrush(ToD2DColor(thumb_col))) {
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumb_x, cy), rad, rad), b);
    }
}

float VolumeSliderValueFromX(RectF rect, float x_dip, bool compact) noexcept {
    const float inset = compact ? 7.0f : 14.0f;
    const float tw    = std::max(1.0f, rect.w - inset * 2.0f);
    return std::clamp((x_dip - (rect.x + inset)) / tw, 0.0f, 1.0f);
}

void DrawBadge(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& /*pal*/,
    RectF               rect,
    std::wstring_view   text,
    UiColor             bg,
    UiColor             fg,
    float               font_size) noexcept {
    DrawRoundedSurface(surf, rect, rect.h * 0.5f, bg);
    DrawTextEllipsis(surf, gpu, rect.Inset(6.0f, 0.0f), text, fg, font_size, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DrawDeviceRoutePill(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    std::wstring_view   text,
    RoutePillState      state,
    bool                hovered,
    bool                pressed) noexcept {
    // Verbatim QuickPanelWindow.RenderDevicePills 3-state styling (r=7)
    const bool is_native = (state == RoutePillState::Native);
    const bool is_mirror = (state == RoutePillState::Mirror);

    UiColor bg = is_native ? pal.device_native_bg
               : is_mirror ? pal.overlay
               : pal.surface_bg;
    if (!is_native) {
        if (pressed)      bg = pal.nav_hover;
        else if (hovered) bg = is_mirror ? pal.nav_selected : pal.surface_alt;
    }

    const UiColor fg = is_native ? pal.device_native_fg : pal.text_primary;
    const UiColor bd = is_native ? pal.accent
                     : is_mirror ? (hovered ? pal.accent : pal.device_mirror_border)
                     : pressed ? pal.accent_pressed
                     : hovered ? pal.accent
                     : pal.border;

    DrawRoundedSurface(surf, rect, 7.0f, bg, bd, is_mirror ? 1.25f : 1.0f);
    DrawTextEllipsis(
        surf,
        gpu,
        rect.Inset(6.0f, 0.0f),
        text,
        fg,
        11.5f,
        (is_native || is_mirror) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DrawCheckBoxBox(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               box,
    bool                checked,
    bool                hovered) noexcept {
    if (checked) {
        DrawRoundedSurface(surf, box, 5.0f, hovered ? pal.accent_hover : pal.accent);
        DrawVectorIcon(surf, gpu, box.Inset(3.0f, 3.0f), IconGlyph::Check, pal.on_accent, 2.2f);
    } else {
        DrawRoundedSurface(surf, box, 5.0f, UiColor{ 0, 0, 0, 0 }, hovered ? pal.accent : pal.border, 1.5f);
    }
}

void DrawSegmentedSwitch(
    PanelSurface&            surf,
    GpuContext&              gpu,
    const ThemePalette&      pal,
    RectF                    track,
    const std::wstring_view* labels,
    int                      count,
    int                      selected_idx,
    float                    indicator_pos,
    int                      hover_idx,
    HitMap&                  hits,
    HitKind                  hit_kind,
    uint32_t                 hit_id_base,
    bool                     use_sub_id,
    float                    font_size) noexcept {
    if (count <= 0 || track.w <= 4.0f || track.h <= 4.0f) return;

    // Verbatim UiSegmentedSwitch.DrawTextSegments
    DrawRoundedSurface(surf, track, 7.0f, pal.surface_alt, pal.border, 1.0f);

    const RectF inner = track.Inset(2.0f, 2.0f);
    const float cell_w = inner.w / static_cast<float>(count);
    const float pos = std::clamp(indicator_pos, 0.0f, static_cast<float>(count - 1));

    // Hover background for non-selected cells
    for (int i = 0; i < count; ++i) {
        const RectF cell{ inner.x + static_cast<float>(i) * cell_w, inner.y, cell_w, inner.h };
        if (i == hover_idx && i != selected_idx) {
            DrawRoundedSurface(surf, cell, 5.0f, pal.nav_hover);
        }
    }

    // Sliding active indicator
    const RectF ind{ inner.x + pos * cell_w, inner.y, cell_w, inner.h };
    const UiColor active_fill   = BlendColor(pal.surface_bg, pal.accent, pal.dark ? 0.16f : 0.10f);
    const UiColor active_border = pal.accent.WithAlphaFraction(pal.dark ? 0.48f : 0.36f);
    DrawRoundedSurface(surf, ind, 5.0f, active_fill, active_border, 1.0f);

    // Register hits & draw segment labels with smooth ink blend
    for (int i = 0; i < count; ++i) {
        const RectF cell{ inner.x + static_cast<float>(i) * cell_w, inner.y, cell_w, inner.h };
        if (use_sub_id) {
            hits.Add(cell, hit_kind, hit_id_base, i);
        } else {
            hits.Add(cell, hit_kind, hit_id_base + static_cast<uint32_t>(i), 0);
        }

        const float sel_t = std::clamp(1.0f - std::abs(pos - static_cast<float>(i)), 0.0f, 1.0f);
        const UiColor base_ink = (i == hover_idx) ? pal.text_primary : pal.text_secondary;
        const UiColor sel_ink  = pal.dark ? pal.text_primary : pal.accent;
        const UiColor ink      = BlendColor(base_ink, sel_ink, sel_t);

        DrawTextEllipsis(
            surf,
            gpu,
            cell.Inset(4.0f, 0.0f),
            labels[i],
            ink,
            font_size,
            (i == selected_idx) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void DrawSettingsSectionHeader(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    IconGlyph           icon,
    std::wstring_view   title) noexcept {
    DrawVectorIcon(
        surf,
        gpu,
        RectF{ rect.x, rect.CenterY() - 9.0f, 18.0f, 18.0f },
        icon,
        pal.accent,
        1.8f);
    DrawTextEllipsis(
        surf,
        gpu,
        RectF{ rect.x + 26.0f, rect.y, std::max(1.0f, rect.w - 26.0f), rect.h },
        title,
        pal.text_primary,
        13.5f,
        DWRITE_FONT_WEIGHT_SEMI_BOLD);
}

void DrawScrollbar(
    PanelSurface&       surf,
    const ThemePalette& pal,
    RectF               track_rect,
    float               content_h,
    float               view_h,
    float               scroll_y,
    bool                hovered,
    bool                dragging) noexcept {
    if (content_h <= view_h + 0.5f || track_rect.h <= 8.0f) {
        return;
    }

    const float ratio   = std::clamp(view_h / content_h, 0.0f, 1.0f);
    const float thumb_h = std::min(track_rect.h, std::max(28.0f, track_rect.h * ratio));
    const float max_scr = std::max(1.0f, content_h - view_h);
    const float frac    = std::clamp(scroll_y / max_scr, 0.0f, 1.0f);
    const float thumb_y = track_rect.y + (track_rect.h - thumb_h) * frac;

    const bool  hot = hovered || dragging;
    const float w   = std::min(track_rect.w, hot ? 6.0f : 4.0f);
    // Right-aligned inside the outer gutter track so the scrollbar hugs the window edge without encroaching on content
    const float x   = track_rect.Right() - w - 1.0f;

    const UiColor col = dragging ? pal.accent
                      : hot ? pal.text_primary.WithAlphaFraction(0.88f)
                      : pal.text_secondary.WithAlphaFraction(0.55f);
    DrawRoundedSurface(surf, RectF{ x, thumb_y, w, thumb_h }, w * 0.5f, col);
}

std::wstring ShortDeviceName(std::wstring_view full) {
    if (full.empty()) return {};
    // Strip trailing "(...)" driver suffix just like UiPrimitives.ShortDeviceName
    const size_t paren = full.find(L'(');
    std::wstring_view head = (paren != std::wstring_view::npos && paren > 0) ? full.substr(0, paren) : full;
    while (!head.empty() && head.front() == L' ') head.remove_prefix(1);
    while (!head.empty() && head.back() == L' ')  head.remove_suffix(1);
    if (head.empty()) head = full;

    if (head.size() <= 12) {
        return std::wstring(head);
    }
    std::wstring out(head.substr(0, 11));
    out.push_back(L'\u2026');
    return out;
}

float MeasureTextWidthDip(
    GpuContext&        gpu,
    std::wstring_view  text,
    float              font_size_dip,
    DWRITE_FONT_WEIGHT weight) noexcept {
    return gpu.MeasureTextWidthDip(text, font_size_dip, weight);
}

float MeasureSecondaryButtonWidth(
    GpuContext&       gpu,
    std::wstring_view text,
    float             font_size_dip,
    bool              has_icon,
    bool              bold,
    float             min_width_dip) noexcept {
    const float tw = std::ceil(gpu.MeasureTextWidthDip(
        text,
        font_size_dip,
        bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL));
    const float chrome = has_icon ? 36.0f : 18.0f; // pad*2 + icon + gap + safety margin
    return std::max(min_width_dip, tw + chrome);
}

float EstimateTextWidthDip(std::wstring_view text, float font_size_dip) noexcept {
    float w = 0.0f;
    const float scale = font_size_dip / 12.0f;
    for (wchar_t c : text) {
        w += ((c > 0x00FF) ? 12.6f : 7.0f) * scale;
    }
    return w;
}

float EaseOutCubic(float t) noexcept {
    const float c = std::clamp(t, 0.0f, 1.0f);
    const float u = 1.0f - c;
    return 1.0f - (u * u * u);
}

float StepPeakSmooth(float current, float target, float dt_sec) noexcept {
    // Matches original UiPrimitives.UpdateVolumePeak: instant attack (max), 0.72 per 50ms decay (tau = 0.152s)
    const float dt = std::clamp(dt_sec, 0.004f, 0.1f);
    const float t  = std::isfinite(target) ? std::clamp(target, 0.0f, 1.0f) : 0.0f;
    const float decayed = current * std::exp(-dt / 0.152f);
    float next = std::max(t, decayed);
    if (next < 0.005f) {
        next = 0.0f;
    }
    return std::clamp(next, 0.0f, 1.0f);
}

} // namespace sr::ui
