#include "views/theme_tokens.hpp"

#include "sr_platform/win_raii.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <cmath>

namespace sr::ui {

namespace {

constexpr UiColor kBlack = UiColor{ 0.0f, 0.0f, 0.0f, 1.0f };
constexpr UiColor kWhite = UiColor{ 1.0f, 1.0f, 1.0f, 1.0f };

UiColor ColorFromColorRef(COLORREF c, float a = 1.0f) noexcept {
    return UiColor{
        static_cast<float>(GetRValue(c)) / 255.0f,
        static_cast<float>(GetGValue(c)) / 255.0f,
        static_cast<float>(GetBValue(c)) / 255.0f,
        a
    };
}

double LinearizeChannel(float ch) noexcept {
    const double v = static_cast<double>(std::clamp(ch, 0.0f, 1.0f));
    return (v <= 0.04045) ? (v / 12.92) : std::pow((v + 0.055) / 1.055, 2.4);
}

double RelativeLuminance(UiColor c) noexcept {
    return 0.2126 * LinearizeChannel(c.r)
         + 0.7152 * LinearizeChannel(c.g)
         + 0.0722 * LinearizeChannel(c.b);
}

double ContrastRatio(UiColor a, UiColor b) noexcept {
    const double la = RelativeLuminance(a);
    const double lb = RelativeLuminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

bool IsNearExtremeNeutral(uint8_t r, uint8_t g, uint8_t b) noexcept {
    return (r >= 238u && g >= 238u && b >= 238u) || (r <= 18u && g <= 18u && b <= 18u);
}

UiColor QuerySystemAccentColor() noexcept {
    // 1. Prefer Windows 10/11 Explorer AccentColorMenu (ABGR) or AccentPalette[3] (primary system accent)
    {
        sr::platform::UniqueRegKey key;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                0,
                KEY_QUERY_VALUE,
                key.Put()) == ERROR_SUCCESS) {
            DWORD val  = 0;
            DWORD type = 0;
            DWORD size = sizeof(val);
            if (::RegQueryValueExW(key.Get(), L"AccentColorMenu", nullptr, &type, reinterpret_cast<BYTE*>(&val), &size) == ERROR_SUCCESS &&
                type == REG_DWORD) {
                const uint8_t r = static_cast<uint8_t>(val & 0xFFu);
                const uint8_t g = static_cast<uint8_t>((val >> 8) & 0xFFu);
                const uint8_t b = static_cast<uint8_t>((val >> 16) & 0xFFu);
                if (!IsNearExtremeNeutral(r, g, b)) {
                    return MakeRgba(r, g, b, 1.0f);
                }
            }

            BYTE palette[32]{};
            DWORD ptype = 0;
            DWORD psize = sizeof(palette);
            if (::RegQueryValueExW(key.Get(), L"AccentPalette", nullptr, &ptype, palette, &psize) == ERROR_SUCCESS &&
                ptype == REG_BINARY && psize >= 16u) {
                // Index 3 (offset 12) is Windows' standard AccentBase color (RGBA bytes)
                const uint8_t r = palette[12];
                const uint8_t g = palette[13];
                const uint8_t b = palette[14];
                if (!IsNearExtremeNeutral(r, g, b)) {
                    return MakeRgba(r, g, b, 1.0f);
                }
            }
        }
    }

    // 2. Fallback to DWM colorization color if non-extreme
    DWORD argb   = 0;
    BOOL  opaque = FALSE;
    if (SUCCEEDED(::DwmGetColorizationColor(&argb, &opaque)) && (argb & 0x00FFFFFFu) != 0u) {
        const uint8_t r = static_cast<uint8_t>((argb >> 16) & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((argb >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>(argb & 0xFFu);
        if (!IsNearExtremeNeutral(r, g, b)) {
            return MakeRgba(r, g, b, 1.0f);
        }
    }

    // 3. Safe high-contrast neutral slate fallback when Windows accent is pure white/black
    return MakeRgba(0x4B, 0x6C, 0xB7, 1.0f);
}

UiColor ResolveAccent(int preset) noexcept {
    // Verbatim SonicRoute UiTheme.cs accent colors + Mini Amber & System options
    switch (preset) {
    case 1: return MakeRgba(0x22, 0xC5, 0x5E, 1.0f); // Green
    case 2: return MakeRgba(0xEC, 0x48, 0x99, 1.0f); // Rose / Purple
    case 3: return MakeRgba(0xF5, 0x9E, 0x0B, 1.0f); // Amber
    case 4: return QuerySystemAccentColor();          // System
    case 0:
    default: return MakeRgba(0x2F, 0x80, 0xED, 1.0f); // SonicRoute Signature Blue
    }
}

} // namespace

bool IsSystemAppsDark() noexcept {
    sr::platform::UniqueRegKey key;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            KEY_QUERY_VALUE,
            key.Put()) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val  = 1;
    DWORD type = 0;
    DWORD size = sizeof(val);
    if (::RegQueryValueExW(
            key.Get(),
            L"AppsUseLightTheme",
            nullptr,
            &type,
            reinterpret_cast<BYTE*>(&val),
            &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return val == 0;
    }
    return false;
}

bool IsSystemTaskbarLight() noexcept {
    sr::platform::UniqueRegKey key;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            KEY_QUERY_VALUE,
            key.Put()) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val  = 0;
    DWORD type = 0;
    DWORD size = sizeof(val);
    if (::RegQueryValueExW(
            key.Get(),
            L"SystemUsesLightTheme",
            nullptr,
            &type,
            reinterpret_cast<BYTE*>(&val),
            &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return val != 0;
    }
    return false;
}

bool IsHighContrast() noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE) {
        return (hc.dwFlags & HCF_HIGHCONTRASTON) != 0u;
    }
    return false;
}

bool ResolveDarkMode(int theme_mode) noexcept {
    if (theme_mode == 1) return false;
    if (theme_mode == 2) return true;
    return IsSystemAppsDark();
}

UiColor ResolveAccentSwatchColor(int preset) noexcept {
    return ResolveAccent(preset);
}

ThemePalette BuildThemePalette(
    int  theme_mode,
    int  accent_preset,
    bool backdrop_active,
    int  background_opacity,
    bool backdrop_provides_fill) noexcept {
    ThemePalette p{};
    p.high_contrast = IsHighContrast();

    if (p.high_contrast) {
        p.dark                 = true;
        p.opacity_percent      = 100;
        p.window_bg_solid      = ColorFromColorRef(::GetSysColor(COLOR_WINDOW), 1.0f);
        p.window_bg            = p.window_bg_solid;
        p.surface_bg           = ColorFromColorRef(::GetSysColor(COLOR_BTNFACE), 1.0f);
        p.surface_bg_alpha     = p.surface_bg;
        p.surface_alt          = p.window_bg_solid;
        p.surface_card         = p.window_bg_solid;
        p.surface_card_alpha   = p.surface_card;
        p.nav_hover            = ColorFromColorRef(::GetSysColor(COLOR_HIGHLIGHT), 0.25f);
        p.nav_selected         = ColorFromColorRef(::GetSysColor(COLOR_HIGHLIGHT), 0.35f);
        p.overlay              = ColorFromColorRef(::GetSysColor(COLOR_HIGHLIGHT), 0.22f);
        p.text_primary         = ColorFromColorRef(::GetSysColor(COLOR_WINDOWTEXT), 1.0f);
        p.text_secondary       = ColorFromColorRef(::GetSysColor(COLOR_GRAYTEXT), 1.0f);
        p.on_accent            = ColorFromColorRef(::GetSysColor(COLOR_HIGHLIGHTTEXT), 1.0f);
        p.border               = ColorFromColorRef(::GetSysColor(COLOR_WINDOWTEXT), 1.0f);
        p.slider_bg            = ColorFromColorRef(::GetSysColor(COLOR_GRAYTEXT), 0.65f);
        p.accent               = ColorFromColorRef(::GetSysColor(COLOR_HIGHLIGHT), 1.0f);
        p.accent_hover         = ColorFromColorRef(::GetSysColor(COLOR_HOTLIGHT), 1.0f);
        p.accent_pressed       = p.accent;
        p.accent_disabled      = p.text_secondary;
        p.accent_peak          = p.on_accent;
        p.accent_inverse       = UiColor{ 1.0f - p.accent.r, 1.0f - p.accent.g, 1.0f - p.accent.b, 1.0f };
        p.device_native_bg     = p.accent;
        p.device_native_fg     = p.on_accent;
        p.device_mirror_border = p.accent;
        p.success              = MakeRgba(0x16, 0xA3, 0x4A, 1.0f);
        p.danger               = MakeRgba(0xDC, 0x26, 0x26, 1.0f);
        p.danger_subtle        = MakeRgba(0xDC, 0x26, 0x26, 0.22f);
        p.warning              = MakeRgba(0xF5, 0xB8, 0x41, 1.0f);
        return p;
    }

    const bool dark = ResolveDarkMode(theme_mode);
    p.dark = dark;

    const UiColor win_solid = dark ? MakeRgba(0x1E, 0x1E, 0x1E, 1.0f) : MakeRgba(0xF7, 0xF8, 0xFA, 1.0f);

    UiColor acc = ResolveAccent(accent_preset);
    // Ensure System Accent (preset 4) always retains usable contrast against the active theme surface
    if (accent_preset == 4) {
        const UiColor nudge_target = dark ? kWhite : kBlack;
        for (int i = 0; i < 6 && ContrastRatio(acc, win_solid) < 2.6; ++i) {
            acc = BlendColor(acc, nudge_target, 0.18f);
        }
    }

    p.accent          = acc;
    p.accent_hover    = BlendColor(acc, dark ? kWhite : kBlack, dark ? 0.14f : 0.10f);
    p.accent_pressed  = BlendColor(acc, dark ? kBlack : kWhite, 0.12f);
    p.accent_disabled = BlendColor(acc, MakeRgba(128, 128, 128, 1.0f), 0.55f);

    // Exact UiTheme.cs peak derivation
    const int brightness = static_cast<int>(acc.r * 255.0f * 299.0f + acc.g * 255.0f * 587.0f + acc.b * 255.0f * 114.0f) / 1000;
    const bool near_ext  = dark ? (brightness >= 220) : (brightness <= 40);
    const UiColor peak_t = dark ? (near_ext ? kBlack : kWhite) : (near_ext ? kWhite : kBlack);
    p.accent_peak        = BlendColor(acc, peak_t, near_ext ? 0.60f : (dark ? 0.82f : 0.68f));
    p.accent_inverse     = UiColor{ 1.0f - acc.r, 1.0f - acc.g, 1.0f - acc.b, 1.0f };
    // Match mainline SonicRoute UiTheme.cs: crisp white ink/knob on all standard accents,
    // switching to dark ink only on genuinely very bright custom/system accents.
    p.on_accent          = (accent_preset == 4 && RelativeLuminance(acc) > 0.52) ? kBlack : kWhite;

    // Exact UiTheme.cs v1.36 desktop palette + BackgroundOpacity (0..100, default 85)
    // Avoid double-opacity stacking across Acrylic (SWCA fills window), Mica Alt, and Solid modes.
    const int   op    = std::clamp(background_opacity, 0, 100);
    const float alpha = static_cast<float>(op) / 100.0f;
    p.opacity_percent = op;
    p.window_bg_solid = win_solid;

    p.surface_bg   = dark ? MakeRgba(0x2B, 0x2B, 0x2B, 1.0f) : MakeRgba(0xFF, 0xFF, 0xFF, 1.0f);
    p.surface_alt  = dark ? MakeRgba(0x25, 0x25, 0x25, 1.0f) : MakeRgba(0xF1, 0xF3, 0xF6, 1.0f);
    p.surface_card = dark ? MakeRgba(0x23, 0x23, 0x23, 1.0f) : MakeRgba(0xFA, 0xFB, 0xFC, 1.0f);

    if (backdrop_active && backdrop_provides_fill) {
        // SWCA Acrylic already paints the blurred & tinted window fill at exact opacity_percent.
        p.window_bg          = p.window_bg_solid.WithAlpha(0.0f);
        p.surface_bg_alpha   = p.surface_bg.WithAlpha(alpha * 0.72f);
        p.surface_card_alpha = p.surface_card.WithAlpha(alpha * 0.78f);
    } else if (backdrop_active) {
        // Soft BlurBehind / Mica: D2D paints opacity-scaled tint directly over the soft backdrop.
        p.window_bg          = p.window_bg_solid.WithAlpha(alpha);
        p.surface_bg_alpha   = p.surface_bg.WithAlpha(alpha * 0.76f);
        p.surface_card_alpha = p.surface_card.WithAlpha(alpha * 0.82f);
    } else {
        // Solid mode: direct per-pixel alpha transparency without DWM blur.
        p.window_bg          = p.window_bg_solid.WithAlpha(alpha);
        p.surface_bg_alpha   = p.surface_bg.WithAlpha((op >= 100) ? 1.0f : (alpha * 0.80f));
        p.surface_card_alpha = p.surface_card.WithAlpha((op >= 100) ? 1.0f : (alpha * 0.85f));
    }
    p.text_primary   = dark ? MakeRgba(0xF3, 0xF4, 0xF6, 1.0f) : MakeRgba(0x1F, 0x29, 0x37, 1.0f);
    UiColor sec      = dark ? MakeRgba(0x9C, 0xA3, 0xAF, 1.0f) : MakeRgba(0x6B, 0x72, 0x80, 1.0f);
    // Boost secondary text contrast over translucent backdrops (matches mainline UiTheme.BackdropSecondaryText)
    if (op < 75) {
        const float boost = (1.0f - static_cast<float>(op) / 75.0f) * 0.42f;
        sec = BlendColor(sec, p.text_primary, boost);
    }
    p.text_secondary = sec;
    p.border         = dark ? MakeRgba(0x3C, 0x3C, 0x3C, 1.0f) : MakeRgba(0xE5, 0xE7, 0xEB, 1.0f);
    p.nav_hover      = dark ? MakeRgba(0x33, 0x33, 0x33, 1.0f) : MakeRgba(0xED, 0xF0, 0xF5, 1.0f);
    p.nav_selected   = dark ? acc.WithAlpha(0.28f) : BlendColor(acc, kWhite, 0.86f);
    p.slider_bg      = dark ? MakeRgba(0x4B, 0x4B, 0x4B, 1.0f) : MakeRgba(0xD8, 0xDC, 0xE2, 1.0f);
    p.overlay        = dark ? BlendColor(acc, kBlack, 0.78f) : BlendColor(acc, kWhite, 0.90f);

    p.device_native_bg = dark ? BlendColor(acc, kBlack, 0.54f) : BlendColor(acc, kWhite, 0.75f);
    const UiColor dark_ink = MakeRgba(0x11, 0x18, 0x27, 1.0f);
    if (ContrastRatio(p.device_native_bg, p.text_primary) >= 4.5) {
        p.device_native_fg = p.text_primary;
    } else if (ContrastRatio(p.device_native_bg, dark_ink) >= 4.5) {
        p.device_native_fg = dark_ink;
    } else {
        p.device_native_fg = (RelativeLuminance(p.device_native_bg) > 0.179) ? kBlack : kWhite;
    }
    p.device_mirror_border = dark ? BlendColor(acc, kBlack, 0.45f) : BlendColor(acc, kWhite, 0.65f);

    p.success       = MakeRgba(0x16, 0xA3, 0x4A, 1.0f);
    p.danger        = MakeRgba(0xDC, 0x26, 0x26, 1.0f);
    p.danger_subtle = MakeRgba(0xDC, 0x26, 0x26, dark ? 0.22f : 0.12f);
    p.warning       = dark ? MakeRgba(0xF5, 0xB8, 0x41, 1.0f) : MakeRgba(0xD9, 0x77, 0x06, 1.0f);

    return p;
}

} // namespace sr::ui
