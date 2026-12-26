#pragma once

#include "gfx/gpu_context.hpp"
#include "gfx/panel_surface.hpp"
#include "views/theme_tokens.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sr::ui {

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    [[nodiscard]] constexpr float Right() const noexcept { return x + w; }
    [[nodiscard]] constexpr float Bottom() const noexcept { return y + h; }
    [[nodiscard]] constexpr float CenterX() const noexcept { return x + w * 0.5f; }
    [[nodiscard]] constexpr float CenterY() const noexcept { return y + h * 0.5f; }
    [[nodiscard]] constexpr bool Contains(float px, float py) const noexcept {
        return px >= x && px < (x + w) && py >= y && py < (y + h);
    }
    [[nodiscard]] constexpr RectF Inset(float dx, float dy) const noexcept {
        return RectF{ x + dx, y + dy, (w > dx * 2.0f) ? (w - dx * 2.0f) : 0.0f, (h > dy * 2.0f) ? (h - dy * 2.0f) : 0.0f };
    }
    [[nodiscard]] inline D2D1_RECT_F ToD2D() const noexcept {
        return D2D1::RectF(x, y, x + w, y + h);
    }
};

[[nodiscard]] inline D2D1_COLOR_F ToD2DColor(UiColor c) noexcept {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

enum class HitKind : uint16_t {
    None = 0,
    TitlePin,
    HeaderClose,
    ClearToast,
    MasterCombo,
    MasterMute,
    MasterSlider,
    ToggleExtra,
    AppMute,
    AppSlider,
    AppRowExpand,
    AppRouteOutput,
    AppRouteInput,
    GlobalMicMute,
    OpenSettings,
    ResizeGripTop,
    ResizeGripBottom,
    ScrollbarTrack,
    // Extra panel hits
    TabSelect,
    FlowToggle,
    DeviceRow,
    DeviceSetDefault,
    DeviceSetComms,
    DeviceMute,
    DeviceSlider,
    DeviceToggleHide,
    DeviceRename,
    DeviceClearAlias,
    ToggleDevicesSection,
    ShowAllHidden,
    SettingChoice,
    SettingToggle,
    SettingOpacitySlider,
    SettingHotkeyRecord,
    SettingHotkeyDefault,
    SettingHotkeyClear,
    SettingAdjustPos,
    SettingResetPos,
    SettingOpenDataDir,
    SettingResetAllRoutes,
    SettingExit,
    // Popup hits
    PopupItem,
};

struct HitItem {
    RectF    rect{};
    HitKind  kind   = HitKind::None;
    uint32_t id     = 0;
    int32_t  sub_id = 0;
    float    aux    = 0.0f;

    [[nodiscard]] bool SameTarget(const HitItem& o) const noexcept {
        return kind == o.kind && id == o.id && sub_id == o.sub_id;
    }
};

// Zero-per-frame-allocation retained hit map with clip stack & keyboard focus tab-stop traversal
class HitMap {
public:
    void Clear() noexcept {
        items_.clear();
        clip_stack_.clear();
    }
    void Reserve(size_t n) { items_.reserve(n); }

    void PushClip(RectF clip) {
        if (!clip_stack_.empty()) {
            const RectF& top = clip_stack_.back();
            const float x0 = (clip.x > top.x) ? clip.x : top.x;
            const float y0 = (clip.y > top.y) ? clip.y : top.y;
            const float x1 = (clip.Right() < top.Right()) ? clip.Right() : top.Right();
            const float y1 = (clip.Bottom() < top.Bottom()) ? clip.Bottom() : top.Bottom();
            clip = RectF{ x0, y0, (x1 > x0) ? (x1 - x0) : 0.0f, (y1 > y0) ? (y1 - y0) : 0.0f };
        }
        clip_stack_.push_back(clip);
    }

    void PopClip() noexcept {
        if (!clip_stack_.empty()) {
            clip_stack_.pop_back();
        }
    }

    void Add(RectF r, HitKind kind, uint32_t id = 0, int32_t sub_id = 0, float aux = 0.0f) {
        if (!clip_stack_.empty()) {
            const RectF& c = clip_stack_.back();
            const float x0 = (r.x > c.x) ? r.x : c.x;
            const float y0 = (r.y > c.y) ? r.y : c.y;
            const float x1 = (r.Right() < c.Right()) ? r.Right() : c.Right();
            const float y1 = (r.Bottom() < c.Bottom()) ? r.Bottom() : c.Bottom();
            if (x1 <= x0 || y1 <= y0) {
                return;
            }
            r = RectF{ x0, y0, x1 - x0, y1 - y0 };
        }
        items_.push_back(HitItem{ r, kind, id, sub_id, aux });
    }

    [[nodiscard]] const HitItem* HitTest(float x, float y) const noexcept {
        for (size_t i = items_.size(); i > 0; --i) {
            const auto& item = items_[i - 1];
            if (item.rect.Contains(x, y)) {
                return &item;
            }
        }
        return nullptr;
    }

    [[nodiscard]] const std::vector<HitItem>& Items() const noexcept { return items_; }

private:
    std::vector<HitItem> items_;
    std::vector<RectF>   clip_stack_;
};

// Exact original UiPrimitives + UiSegmentedSwitch drawing primitives (zero per-frame allocations)
void DrawRoundedSurface(
    PanelSurface& surf,
    RectF         rect,
    float         radius,
    UiColor       fill,
    UiColor       border_color = UiColor{ 0, 0, 0, 0 },
    float         border_width = 1.0f) noexcept;

void DrawFocusRing(PanelSurface& surf, const ThemePalette& pal, RectF rect, float radius = 6.0f) noexcept;

void DrawVectorIcon(
    PanelSurface& surf,
    GpuContext&   gpu,
    RectF         rect,
    IconGlyph     glyph,
    UiColor       color,
    float         stroke_width = 1.8f,
    float         rotate_deg   = 0.0f) noexcept;

void DrawTextEllipsis(
    PanelSurface&              surf,
    GpuContext&                gpu,
    RectF                      rect,
    std::wstring_view          text,
    UiColor                    color,
    float                      size_dip   = 12.5f,
    DWRITE_FONT_WEIGHT         weight     = DWRITE_FONT_WEIGHT_NORMAL,
    DWRITE_TEXT_ALIGNMENT      align      = DWRITE_TEXT_ALIGNMENT_LEADING,
    DWRITE_PARAGRAPH_ALIGNMENT para_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
    bool                       ellipsis   = true) noexcept;

// Verbatim UiPrimitives.DrawSecondaryButton
void DrawSecondaryButton(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    std::wstring_view   text,
    IconGlyph           icon     = IconGlyph::Count,
    bool                active   = false,
    bool                hovered  = false,
    bool                pressed  = false,
    bool                danger   = false,
    bool                enabled  = true,
    float               radius   = 6.0f,
    float               font_size = 12.5f) noexcept;

// Verbatim UiPrimitives.DrawGhostIconButton / DrawMuteIconButton
void DrawGhostIconButton(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    IconGlyph           glyph,
    UiColor             icon_color,
    bool                hovered   = false,
    bool                pressed   = false,
    bool                active_bg = false,
    float               radius    = 6.0f,
    float               icon_sz   = 15.0f) noexcept;

void DrawMuteIconButton(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    IconGlyph           glyph,
    bool                muted,
    bool                hovered,
    bool                pressed,
    float               icon_sz = 16.0f,
    float               radius  = 8.0f) noexcept;

// Verbatim ToggleControls.xaml AutomationSwitch (34x20 track, r=10, 16 DIP OnAccent thumb)
void DrawToggleSwitch(
    PanelSurface&       surf,
    const ThemePalette& pal,
    RectF               rect,
    bool                checked,
    bool                hovered,
    bool                enabled = true) noexcept;

// Verbatim UiPrimitives.DrawVolumeSlider (outlined 17 DIP thumb for master, compact 7/8 DIP thumb for rows,
// embedded AccentPeak bar inside active fill, AccentInverse muted state)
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
    bool                compact = true,
    bool                enabled = true) noexcept;

[[nodiscard]] float VolumeSliderValueFromX(RectF rect, float x_dip, bool compact = true) noexcept;

// Verbatim UiPrimitives.DrawBadge (capsule pill badge)
void DrawBadge(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    std::wstring_view   text,
    UiColor             bg,
    UiColor             fg,
    float               font_size = 10.0f) noexcept;

enum class RoutePillState : uint8_t {
    Normal = 0,
    Native = 1,
    Mirror = 2,
};

// Verbatim QuickPanelWindow 3-state device routing pill:
//   Native: DeviceNativeBg + DeviceNativeFg + Accent border
//   Mirror: Overlay + TextPrimary + Accent border
//   Normal: SurfaceBg + Border
void DrawDeviceRoutePill(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    std::wstring_view   text,
    RoutePillState      state,
    bool                hovered,
    bool                pressed = false) noexcept;

// Verbatim UiPrimitives.DrawCheckBox 18x18 rounded checkbox (r=5)
void DrawCheckBoxBox(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               box,
    bool                checked,
    bool                hovered) noexcept;

// Verbatim UiSegmentedSwitch.DrawTextSegments with smooth sliding indicator position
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
    uint32_t                 hit_id_base = 0,
    bool                     use_sub_id  = false,
    float                    font_size   = 11.5f) noexcept;

// Verbatim SettingsControls.xaml SettingsSectionHeader (20x20 Accent icon + 14.5 SemiBold)
void DrawSettingsSectionHeader(
    PanelSurface&       surf,
    GpuContext&         gpu,
    const ThemePalette& pal,
    RectF               rect,
    IconGlyph           icon,
    std::wstring_view   title) noexcept;

// Verbatim UiScrollState.Draw (6 DIP -> 8 DIP hover, r=4, TextSecondary@0.65 / TextPrimary@0.90 / Accent drag)
void DrawScrollbar(
    PanelSurface&       surf,
    const ThemePalette& pal,
    RectF               track_rect,
    float               content_h,
    float               view_h,
    float               scroll_y,
    bool                hovered,
    bool                dragging) noexcept;

// Verbatim UiPrimitives.ShortDeviceName (head before '(', max 12 chars + ellipsis)
[[nodiscard]] std::wstring ShortDeviceName(std::wstring_view full);

// Exact DirectWrite text & button measurement + cubic easing + dt-normalized peak smoothing
[[nodiscard]] float MeasureTextWidthDip(
    GpuContext&        gpu,
    std::wstring_view  text,
    float              font_size_dip,
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL) noexcept;

[[nodiscard]] float MeasureSecondaryButtonWidth(
    GpuContext&       gpu,
    std::wstring_view text,
    float             font_size_dip = 12.0f,
    bool              has_icon      = false,
    bool              bold          = false,
    float             min_width_dip = 0.0f) noexcept;

[[nodiscard]] float EstimateTextWidthDip(std::wstring_view text, float font_size_dip) noexcept;
[[nodiscard]] float EaseOutCubic(float t) noexcept;
[[nodiscard]] float StepPeakSmooth(float current, float target, float dt_sec) noexcept;

} // namespace sr::ui
