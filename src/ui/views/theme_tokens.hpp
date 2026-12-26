#pragma once

#include <algorithm>
#include <cstdint>

namespace sr::ui {

struct UiColor {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;

    [[nodiscard]] constexpr UiColor WithAlpha(float alpha) const noexcept {
        return UiColor{ r, g, b, std::clamp(alpha, 0.0f, 1.0f) };
    }
    [[nodiscard]] constexpr UiColor WithAlphaFraction(float factor) const noexcept {
        return UiColor{ r, g, b, std::clamp(a * std::clamp(factor, 0.0f, 1.0f), 0.0f, 1.0f) };
    }
};

[[nodiscard]] constexpr UiColor MakeRgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) noexcept {
    return UiColor{
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        a
    };
}

[[nodiscard]] constexpr UiColor BlendColor(UiColor a, UiColor b, float t) noexcept {
    const float u = std::clamp(t, 0.0f, 1.0f);
    return UiColor{
        a.r + (b.r - a.r) * u,
        a.g + (b.g - a.g) * u,
        a.b + (b.b - a.b) * u,
        a.a + (b.a - a.a) * u
    };
}

// Verbatim SonicRoute v1.36 UiThemePalette token contract
struct ThemePalette {
    bool    dark            = true;
    bool    high_contrast   = false;
    int     opacity_percent = 50;

    UiColor window_bg{};          // WindowBgAlpha (WindowBg scaled by opacity_percent)
    UiColor window_bg_solid{};    // Opaque WindowBg (#1E1E1E / #F7F8FA)
    UiColor surface_bg{};         // Opaque SurfaceBg (#2B2B2B / #FFFFFF)
    UiColor surface_bg_alpha{};   // SurfaceBgAlpha (SurfaceBg scaled by opacity_percent)
    UiColor surface_alt{};        // SurfaceAlt (#252525 / #F1F3F6)
    UiColor surface_card{};       // SurfaceCard (#232323 / #FAFBFC)
    UiColor surface_card_alpha{}; // SurfaceCard scaled by opacity_percent
    UiColor nav_hover{};       // NavHover (#333333 / #EDF0F5)
    UiColor nav_selected{};    // NavSelected (Blend Accent -> Black 0.70 / White 0.86)
    UiColor overlay{};         // Overlay (Blend Accent -> Black 0.78 / White 0.90)

    UiColor text_primary{};    // #F3F4F6 / #1F2937
    UiColor text_secondary{};  // #9CA3AF / #6B7280
    UiColor on_accent{};       // Contrast-checked Black/White on Accent

    UiColor border{};          // #3C3C3C / #E5E7EB
    UiColor slider_bg{};       // #4B4B4B / #D8DCE2

    UiColor accent{};
    UiColor accent_hover{};
    UiColor accent_pressed{};
    UiColor accent_disabled{};
    UiColor accent_peak{};     // High-contrast peak highlight inside accent slider fill
    UiColor accent_inverse{};  // Inverted accent used for muted dot & muted slider

    UiColor device_native_bg{};
    UiColor device_native_fg{};
    UiColor device_mirror_border{};

    UiColor success{};         // #16A34A
    UiColor danger{};          // #DC2626
    UiColor danger_subtle{};
    UiColor warning{};         // #F5B841 / #D97706
};

[[nodiscard]] bool IsSystemAppsDark() noexcept;
[[nodiscard]] bool IsSystemTaskbarLight() noexcept;
[[nodiscard]] bool IsHighContrast() noexcept;
[[nodiscard]] bool ResolveDarkMode(int theme_mode) noexcept;

[[nodiscard]] UiColor ResolveAccentSwatchColor(int preset) noexcept;

// Resolves complete original SonicRoute semantic palette (calls DWM color query ONLY when accent_preset == 4).
[[nodiscard]] ThemePalette BuildThemePalette(
    int  theme_mode,
    int  accent_preset,
    bool backdrop_active,
    int  background_opacity     = 50,
    bool backdrop_provides_fill = false) noexcept;

} // namespace sr::ui
