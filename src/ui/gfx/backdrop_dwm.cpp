#include "gfx/backdrop_dwm.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <cmath>

namespace sr::ui {

namespace {

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
constexpr DWORD kDwmwaImmersiveDarkMode = 20u;
#else
constexpr DWORD kDwmwaImmersiveDarkMode = DWMWA_USE_IMMERSIVE_DARK_MODE;
#endif

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
constexpr DWORD kDwmwaWindowCornerPreference = 33u;
#else
constexpr DWORD kDwmwaWindowCornerPreference = DWMWA_WINDOW_CORNER_PREFERENCE;
#endif

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
constexpr DWORD kDwmwaSystemBackdropType = 38u;
#else
constexpr DWORD kDwmwaSystemBackdropType = DWMWA_SYSTEMBACKDROP_TYPE;
#endif

constexpr DWORD kDwmwcpDefault    = 0u;
constexpr DWORD kDwmwcpRound      = 2u;
constexpr DWORD kDwmwcpRoundSmall = 3u;

constexpr DWORD kDwmsbtNone            = 1u;
constexpr DWORD kDwmsbtMainWindow      = 2u; // Mica
constexpr DWORD kDwmsbtTransientWindow = 3u; // Acrylic
constexpr DWORD kDwmsbtTabbedWindow    = 4u; // Mica Alt (richer wallpaper tint)

constexpr DWORD kWcaAccentPolicy              = 19u;
constexpr DWORD kAccentDisabled               = 0u;
constexpr DWORD kAccentEnableBlurBehind       = 3u;
constexpr DWORD kAccentEnableAcrylicBlurBehind = 4u;

struct AccentPolicy {
    DWORD accent_state;
    DWORD accent_flags;
    DWORD gradient_color; // ABGR
    DWORD animation_id;
};

struct WindowCompositionAttribData {
    DWORD  attrib;
    PVOID  pv_data;
    SIZE_T cb_data;
};

using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, WindowCompositionAttribData*);

bool ApplySwcaAccent(HWND hwnd, DWORD accent_state, DWORD gradient_abgr) noexcept {
    static SetWindowCompositionAttributeFn s_fn = nullptr;
    static bool s_resolved = false;
    if (!s_resolved) {
        s_resolved = true;
        if (HMODULE user32 = ::GetModuleHandleW(L"user32.dll")) {
            s_fn = reinterpret_cast<SetWindowCompositionAttributeFn>(
                ::GetProcAddress(user32, "SetWindowCompositionAttribute"));
        }
    }
    if (s_fn == nullptr) {
        return false;
    }

    AccentPolicy policy{};
    policy.accent_state   = accent_state;
    policy.accent_flags   = 0u;
    policy.gradient_color = gradient_abgr;
    policy.animation_id   = 0u;

    WindowCompositionAttribData data{};
    data.attrib  = kWcaAccentPolicy;
    data.pv_data = &policy;
    data.cb_data = sizeof(policy);
    return s_fn(hwnd, &data) != FALSE;
}

struct RtlOsVersionInfoW {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
};

using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);

} // namespace

uint32_t QueryWindowsBuildNumber() noexcept {
    static uint32_t s_cached_build = 0u;
    if (s_cached_build != 0u) {
        return s_cached_build;
    }

    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
        if (fn != nullptr) {
            RtlOsVersionInfoW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (fn(&vi) == 0) {
                s_cached_build = static_cast<uint32_t>(vi.dwBuildNumber);
                return s_cached_build;
            }
        }
    }
    return 0u;
}

bool IsTransparencyEnabled() noexcept {
    sr::platform::UniqueRegKey key;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            KEY_QUERY_VALUE,
            key.Put()) != ERROR_SUCCESS) {
        return true;
    }
    DWORD val  = 1;
    DWORD type = 0;
    DWORD size = sizeof(val);
    if (::RegQueryValueExW(
            key.Get(),
            L"EnableTransparency",
            nullptr,
            &type,
            reinterpret_cast<BYTE*>(&val),
            &size) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return val != 0;
    }
    return true;
}

BackdropState ApplyWindowBackdrop(
    HWND               hwnd,
    BackdropPreference pref,
    bool               dark_mode,
    bool               high_contrast,
    int                opacity_percent,
    bool               shadow_free_corners) noexcept {
    BackdropState st{};
    const uint32_t build = QueryWindowsBuildNumber();
    st.is_win11_22h2     = (build >= 22621u);
    st.high_contrast     = high_contrast;

    if (hwnd == nullptr) {
        return st;
    }

    const BOOL dark_attr = dark_mode ? TRUE : FALSE;
    (void)::DwmSetWindowAttribute(hwnd, kDwmwaImmersiveDarkMode, &dark_attr, sizeof(dark_attr));

    if (build >= 22000u) {
        // DWMWCP_ROUNDSMALL preserves anti-aliased rounded corners on SWCA Acrylic while omitting
        // Windows 11's heavy modal DWM drop shadow that otherwise casts a dark smudge onto docked panels.
        const DWORD corner = high_contrast
            ? kDwmwcpDefault
            : (shadow_free_corners ? kDwmwcpRoundSmall : kDwmwcpRound);
        if (SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner, sizeof(corner)))) {
            st.rounded_by_dwm = !high_contrast;
        }
    }

    const int  op            = std::clamp(opacity_percent, 0, 100);
    const bool transp_ok     = !high_contrast && IsTransparencyEnabled();
    const bool want_backdrop = transp_ok && (pref != BackdropPreference::Solid) && (op < 100);

    if (!want_backdrop) {
        // Solid mode, 100% opacity, High Contrast, or system transparency disabled: clear all DWM backdrops cleanly.
        (void)ApplySwcaAccent(hwnd, kAccentDisabled, 0u);
        if (st.is_win11_22h2) {
            const DWORD none = kDwmsbtNone;
            const MARGINS zero{ 0, 0, 0, 0 };
            (void)::DwmExtendFrameIntoClientArea(hwnd, &zero);
            (void)::DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &none, sizeof(none));
        }
        return st;
    }

    if (pref == BackdropPreference::Acrylic) {
        // Clear Win11 system backdrop first so it does not double-stack behind SWCA Acrylic.
        if (st.is_win11_22h2) {
            const DWORD none = kDwmsbtNone;
            const MARGINS zero{ 0, 0, 0, 0 };
            (void)::DwmExtendFrameIntoClientArea(hwnd, &zero);
            (void)::DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &none, sizeof(none));
        }

        // SWCA ACCENT_ENABLE_ACRYLICBLURBEHIND gives exact 0..99% tint alpha control AND stays active
        // simultaneously on both QuickPanel and ExtraPanel even when one panel is unfocused!
        // Note: alpha=0 disables blur on Windows, so clamp minimum tint alpha to 1 for pure frosted glass at 0%.
        const DWORD r = dark_mode ? 0x1Eu : 0xF7u;
        const DWORD g = dark_mode ? 0x1Eu : 0xF8u;
        const DWORD b = dark_mode ? 0x1Eu : 0xFAu;
        const DWORD a = static_cast<DWORD>(std::clamp(std::lround(static_cast<double>(op) * 2.55), 1L, 252L));
        const DWORD abgr = (a << 24) | (b << 16) | (g << 8) | r;

        if (build >= 17134u && ApplySwcaAccent(hwnd, kAccentEnableAcrylicBlurBehind, abgr)) {
            st.backdrop_active      = true;
            st.provides_window_fill = true;
            return st;
        }

        // Fallback to Win11 DWMSBT_TRANSIENTWINDOW if SWCA is unavailable
        if (st.is_win11_22h2) {
            const MARGINS full{ -1, -1, -1, -1 };
            (void)::DwmExtendFrameIntoClientArea(hwnd, &full);
            const DWORD acrylic = kDwmsbtTransientWindow;
            if (SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &acrylic, sizeof(acrylic)))) {
                st.backdrop_active = true;
            }
        }
        return st;
    }

    // Mica mode: Windows native DWMSBT_MAINWINDOW/TABBEDWINDOW is strictly 100% opaque and drops to flat grey
    // on inactive companion panels, making the opacity slider appear broken. Use soft noiseless SWCA BlurBehind
    // combined with our D2D opacity-controlled tint overlay so Mica is smooth, soft, active on both panels,
    // and visibly responds across the entire 0..100% opacity range!
    if (st.is_win11_22h2) {
        const DWORD none = kDwmsbtNone;
        const MARGINS zero{ 0, 0, 0, 0 };
        (void)::DwmExtendFrameIntoClientArea(hwnd, &zero);
        (void)::DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &none, sizeof(none));
    }

    if (build >= 17134u && ApplySwcaAccent(hwnd, kAccentEnableBlurBehind, 0u)) {
        st.backdrop_active      = true;
        st.provides_window_fill = false; // D2D paints exact opacity-scaled tint over the soft blur
        return st;
    }

    // Fallback to Win11 Mica Alt if SWCA is unavailable
    (void)ApplySwcaAccent(hwnd, kAccentDisabled, 0u);
    if (st.is_win11_22h2) {
        const MARGINS full{ -1, -1, -1, -1 };
        (void)::DwmExtendFrameIntoClientArea(hwnd, &full);
        DWORD mica_alt = kDwmsbtTabbedWindow;
        if (SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &mica_alt, sizeof(mica_alt)))) {
            st.backdrop_active = true;
        } else {
            DWORD mica = kDwmsbtMainWindow;
            if (SUCCEEDED(::DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &mica, sizeof(mica)))) {
                st.backdrop_active = true;
            }
        }
    }

    return st;
}

} // namespace sr::ui
