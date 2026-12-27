#include "shell/tray_native_menu.hpp"

#include "sr_platform/i18n.hpp"

#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace sr::ui {

namespace {

enum class PreferredAppMode : int {
    Default    = 0,
    AllowDark  = 1,
    ForceDark  = 2,
    ForceLight = 3,
    Max        = 4,
};

using SetPreferredAppModeFn = PreferredAppMode(WINAPI*)(PreferredAppMode mode);
using AllowDarkModeForAppFn = BOOL(WINAPI*)(BOOL allow);
using FlushMenuThemesFn     = void(WINAPI*)();

uint32_t QueryWindowsBuildNumberCached() noexcept {
    static uint32_t s_build = 0u;
    if (s_build != 0u) return s_build;
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
    if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"))) {
            OSVERSIONINFOEXW osvi{};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (fn(&osvi) == 0 && osvi.dwBuildNumber > 0) {
                s_build = osvi.dwBuildNumber;
                return s_build;
            }
        }
    }
    s_build = 19041u;
    return s_build;
}

bool QueryHighContrastEnabled() noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    return ::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE
        && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

bool QuerySystemAppsDarkRegistry() noexcept {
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

void ApplyNativeDarkMenuTheme(int theme_mode) noexcept {
    static bool                  s_resolved     = false;
    static uint32_t              s_build        = 0u;
    static FARPROC               s_ord135       = nullptr;
    static FlushMenuThemesFn     s_flush_theme  = nullptr;
    static int                   s_last_applied = -1;

    if (!s_resolved) {
        s_resolved = true;
        s_build    = QueryWindowsBuildNumberCached();
        HMODULE ux = ::GetModuleHandleW(L"uxtheme.dll");
        if (ux == nullptr) {
            ux = ::LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (ux != nullptr) {
            s_ord135      = ::GetProcAddress(ux, MAKEINTRESOURCEA(135));
            s_flush_theme = reinterpret_cast<FlushMenuThemesFn>(::GetProcAddress(ux, MAKEINTRESOURCEA(136)));
        }
    }

    if (s_ord135 == nullptr) {
        return;
    }

    const bool high_contrast = QueryHighContrastEnabled();
    if (s_build >= 18362u) {
        PreferredAppMode mode = PreferredAppMode::AllowDark;
        if (high_contrast) {
            mode = PreferredAppMode::Default;
        } else if (theme_mode == 2) {
            mode = PreferredAppMode::ForceDark;
        } else if (theme_mode == 1) {
            mode = PreferredAppMode::ForceLight;
        } else {
            mode = QuerySystemAppsDarkRegistry() ? PreferredAppMode::ForceDark : PreferredAppMode::ForceLight;
        }
        if (static_cast<int>(mode) != s_last_applied) {
            s_last_applied = static_cast<int>(mode);
            (void)reinterpret_cast<SetPreferredAppModeFn>(s_ord135)(mode);
            if (s_flush_theme != nullptr) {
                s_flush_theme();
            }
        }
    } else if (s_build >= 17763u) {
        // Win10 1809 (build 17763): ordinal 135 is AllowDarkModeForApp(BOOL), not SetPreferredAppMode!
        const BOOL allow = (!high_contrast && (theme_mode == 2 || (theme_mode == 0 && QuerySystemAppsDarkRegistry()))) ? TRUE : FALSE;
        if (static_cast<int>(allow) != s_last_applied) {
            s_last_applied = static_cast<int>(allow);
            (void)reinterpret_cast<AllowDarkModeForAppFn>(s_ord135)(allow);
            if (s_flush_theme != nullptr) {
                s_flush_theme();
            }
        }
    }
}

bool WideEqualsCI(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        if (ca != cb) return false;
    }
    return true;
}

bool IsDeviceHidden(const sr::platform::MiniConfig& cfg, std::wstring_view id) noexcept {
    for (const auto& h : cfg.hidden_device_ids) {
        if (WideEqualsCI(h, id)) return true;
    }
    return false;
}

std::wstring ResolveDeviceLabel(const sr::platform::MiniConfig& cfg, const sr::audio::EndpointInfo& ep) {
    for (const auto& al : cfg.device_aliases) {
        if (WideEqualsCI(al.id, ep.id) && !al.alias.empty()) {
            return al.alias;
        }
    }
    return ep.friendly_name;
}

std::wstring EscapeMenuMnemonics(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size() + 4);
    for (wchar_t c : s) {
        if (c == L'&') out.push_back(L'&');
        out.push_back(c);
    }
    return out;
}

const sr::audio::AppAudioInfo* PickActiveApp(
    const sr::audio::AudioSnapshot* snap,
    uint32_t                        preferred_fg_pid) noexcept {
    if (!snap || snap->apps.empty()) return nullptr;

    const uint32_t fg_pid = (preferred_fg_pid != 0u) ? preferred_fg_pid : snap->foreground_pid;
    if (fg_pid != 0u) {
        for (const auto& app : snap->apps) {
            if (app.is_system_sounds || !app.has_render_session) continue;
            if (app.pid == fg_pid) return &app;
            for (uint32_t sib : app.sibling_pids) {
                if (sib == fg_pid) return &app;
            }
        }
    }
    for (const auto& app : snap->apps) {
        if (!app.is_system_sounds && app.has_active_render) return &app;
    }
    for (const auto& app : snap->apps) {
        if (!app.is_system_sounds && app.has_render_session) return &app;
    }
    return nullptr;
}

struct MenuHandleGuard {
    HMENU h = nullptr;
    ~MenuHandleGuard() noexcept {
        if (h != nullptr) ::DestroyMenu(h);
    }
};

constexpr UINT kCmdToggleQuickPanel  = 1001;
constexpr UINT kCmdOpenExtraPanel    = 1002;
constexpr UINT kCmdAppMuteToggle     = 1010;
constexpr UINT kCmdAppVol25          = 1011;
constexpr UINT kCmdAppVol50          = 1012;
constexpr UINT kCmdAppVol75          = 1013;
constexpr UINT kCmdAppVol100         = 1014;
constexpr UINT kCmdAppRouteFollowSys = 1020;
constexpr UINT kCmdMuteAllMics       = 1030;
constexpr UINT kCmdResetAllRoutes    = 1032;
constexpr UINT kCmdExportDiagnostics = 1033;
constexpr UINT kCmdExit              = 1034;

constexpr UINT kCmdAppRouteBase      = 2000;
constexpr UINT kCmdSysOutputBase     = 3000;

void AppendTextItem(HMENU menu, UINT id, std::wstring_view text, UINT state = MFS_ENABLED) {
    std::wstring escaped = EscapeMenuMnemonics(text);
    MENUITEMINFOW mii{};
    mii.cbSize     = sizeof(mii);
    mii.fMask      = MIIM_ID | MIIM_STRING | MIIM_STATE;
    mii.wID        = id;
    mii.fState     = state;
    mii.dwTypeData = escaped.data();
    ::InsertMenuItemW(menu, ::GetMenuItemCount(menu), TRUE, &mii);
}

void AppendSeparator(HMENU menu) {
    MENUITEMINFOW mii{};
    mii.cbSize = sizeof(mii);
    mii.fMask  = MIIM_FTYPE;
    mii.fType  = MFT_SEPARATOR;
    ::InsertMenuItemW(menu, ::GetMenuItemCount(menu), TRUE, &mii);
}

bool AppendSubmenu(HMENU menu, HMENU sub, std::wstring_view text, UINT state = MFS_ENABLED) {
    std::wstring escaped = EscapeMenuMnemonics(text);
    MENUITEMINFOW mii{};
    mii.cbSize     = sizeof(mii);
    mii.fMask      = MIIM_SUBMENU | MIIM_STRING | MIIM_STATE;
    mii.hSubMenu   = sub;
    mii.fState     = state;
    mii.dwTypeData = escaped.data();
    return ::InsertMenuItemW(menu, ::GetMenuItemCount(menu), TRUE, &mii) != FALSE;
}

} // namespace

void ShowTrayNativeMenu(
    HWND                            owner_hwnd,
    POINT                           anchor_pt,
    bool                            quick_panel_open,
    uint32_t                        preferred_fg_pid,
    const sr::audio::AudioSnapshot* snap,
    const sr::platform::MiniConfig& cfg,
    const TrayMenuCallbacks&        cb,
    void*                           ctx) {
    using sr::platform::StrId;
    using sr::platform::Tr;

    ApplyNativeDarkMenuTheme(cfg.theme_mode);

    MenuHandleGuard root{ ::CreatePopupMenu() };
    if (root.h == nullptr) {
        return;
    }

    // 1. Open / Close Quick Panel (bold default item)
    const std::wstring_view toggle_label = quick_panel_open ? Tr(StrId::Close) : Tr(StrId::TrayMenuOpenPanel);
    AppendTextItem(root.h, kCmdToggleQuickPanel, toggle_label, MFS_ENABLED | MFS_DEFAULT);

    // 2. Mini Settings
    AppendTextItem(root.h, kCmdOpenExtraPanel, Tr(StrId::TrayMenuSettings));
    AppendSeparator(root.h);

    // Collect visible render endpoints
    std::vector<const sr::audio::EndpointInfo*> visible_outputs;
    if (snap != nullptr) {
        visible_outputs.reserve(snap->render_endpoints.size());
        for (const auto& ep : snap->render_endpoints) {
            if (!ep.available) continue;
            if (IsDeviceHidden(cfg, ep.id)) continue;
            visible_outputs.push_back(&ep);
        }
        if (visible_outputs.empty()) {
            for (const auto& ep : snap->render_endpoints) {
                if (ep.available) visible_outputs.push_back(&ep);
            }
        }
    }

    // 3. Active / Current App submenu
    const sr::audio::AppAudioInfo* active_app = PickActiveApp(snap, preferred_fg_pid);
    if (active_app != nullptr) {
        MenuHandleGuard app_sub{ ::CreatePopupMenu() };
        if (app_sub.h != nullptr) {
            AppendTextItem(
                app_sub.h,
                kCmdAppMuteToggle,
                active_app->render_muted ? Tr(StrId::Unmute) : Tr(StrId::Mute),
                active_app->render_muted ? (MFS_ENABLED | MFS_CHECKED) : MFS_ENABLED);
            AppendSeparator(app_sub.h);

            const int cur_pct = static_cast<int>(std::lround(active_app->render_volume * 100.0f));
            const int presets[4] = { 25, 50, 75, 100 };
            const UINT preset_ids[4] = { kCmdAppVol25, kCmdAppVol50, kCmdAppVol75, kCmdAppVol100 };
            for (int i = 0; i < 4; ++i) {
                wchar_t buf[16]{};
                ::swprintf_s(buf, L"%d%%", presets[i]);
                const UINT st = (std::abs(cur_pct - presets[i]) <= 2) ? (MFS_ENABLED | MFS_CHECKED) : MFS_ENABLED;
                AppendTextItem(app_sub.h, preset_ids[i], buf, st);
            }

            AppendSeparator(app_sub.h);
            const bool follow_sys = active_app->routed_render_id.empty();
            AppendTextItem(
                app_sub.h,
                kCmdAppRouteFollowSys,
                Tr(StrId::FollowSystemDefault),
                follow_sys ? (MFS_ENABLED | MFS_CHECKED) : MFS_ENABLED);

            for (size_t i = 0; i < visible_outputs.size() && i < 64; ++i) {
                const auto* ep = visible_outputs[i];
                const bool routed = !follow_sys && WideEqualsCI(active_app->routed_render_id, ep->id);
                AppendTextItem(
                    app_sub.h,
                    kCmdAppRouteBase + static_cast<UINT>(i),
                    ResolveDeviceLabel(cfg, *ep),
                    routed ? (MFS_ENABLED | MFS_CHECKED) : MFS_ENABLED);
            }

            std::wstring title = active_app->display_name.empty() ? active_app->process_name : active_app->display_name;
            if (title.size() > 28) {
                title.resize(27);
                title.push_back(L'\u2026');
            }
            wchar_t pct_buf[24]{};
            ::swprintf_s(pct_buf, L" (%d%%)", cur_pct);
            title.append(pct_buf);
            if (AppendSubmenu(root.h, app_sub.h, title)) {
                app_sub.h = nullptr; // Ownership transferred to root.h
            }
        }
    }

    // 4. System Output submenu
    {
        MenuHandleGuard out_sub{ ::CreatePopupMenu() };
        if (out_sub.h != nullptr) {
            if (visible_outputs.empty()) {
                AppendTextItem(out_sub.h, 0, Tr(StrId::NoDevicesAvailable), MFS_DISABLED);
            } else {
                for (size_t i = 0; i < visible_outputs.size() && i < 64; ++i) {
                    const auto* ep = visible_outputs[i];
                    const bool is_def = (snap != nullptr && WideEqualsCI(snap->default_render_id, ep->id));
                    AppendTextItem(
                        out_sub.h,
                        kCmdSysOutputBase + static_cast<UINT>(i),
                        ResolveDeviceLabel(cfg, *ep),
                        is_def ? (MFS_ENABLED | MFS_CHECKED) : MFS_ENABLED);
                }
            }
            if (AppendSubmenu(root.h, out_sub.h, Tr(StrId::TrayMenuOutputDevices))) {
                out_sub.h = nullptr; // Ownership transferred to root.h
            }
        }
    }

    // 5. Toggle Mute All Mics
    const bool any_mic  = (snap != nullptr && snap->any_mic_present);
    const bool all_mute = (snap != nullptr && snap->all_mics_muted);
    AppendTextItem(
        root.h,
        kCmdMuteAllMics,
        all_mute ? Tr(StrId::TrayMenuUnmuteAllMics) : Tr(StrId::TrayMenuMuteAllMics),
        any_mic ? (all_mute ? (MFS_ENABLED | MFS_CHECKED) : MFS_ENABLED) : MFS_DISABLED);

    AppendSeparator(root.h);

    // 6. Reset All Routes
    AppendTextItem(root.h, kCmdResetAllRoutes, Tr(StrId::TrayMenuResetAllRoutes));

    // 7. Export Diagnostics
    AppendTextItem(root.h, kCmdExportDiagnostics, Tr(StrId::TrayMenuExportDiagnostics));

    AppendSeparator(root.h);

    // 8. Exit
    AppendTextItem(root.h, kCmdExit, Tr(StrId::TrayMenuExit));

    ::SetForegroundWindow(owner_hwnd);
    const UINT align_h = ::GetSystemMetrics(SM_MENUDROPALIGNMENT) != 0 ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    const UINT cmd = static_cast<UINT>(::TrackPopupMenuEx(
        root.h,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | align_h | TPM_BOTTOMALIGN,
        anchor_pt.x,
        anchor_pt.y,
        owner_hwnd,
        nullptr));
    ::PostMessageW(owner_hwnd, WM_NULL, 0, 0);

    if (cmd == 0) {
        return;
    }

    if (cmd == kCmdToggleQuickPanel && cb.on_toggle_quick_panel) {
        cb.on_toggle_quick_panel(ctx);
    } else if (cmd == kCmdOpenExtraPanel && cb.on_open_extra_panel) {
        cb.on_open_extra_panel(ctx);
    } else if (cmd == kCmdAppMuteToggle && active_app && cb.on_set_app_mute) {
        cb.on_set_app_mute(ctx, active_app->pid, sr::audio::MuteOp::Toggle);
    } else if (cmd == kCmdAppVol25 && active_app && cb.on_set_app_volume) {
        cb.on_set_app_volume(ctx, active_app->pid, 0.25f);
    } else if (cmd == kCmdAppVol50 && active_app && cb.on_set_app_volume) {
        cb.on_set_app_volume(ctx, active_app->pid, 0.50f);
    } else if (cmd == kCmdAppVol75 && active_app && cb.on_set_app_volume) {
        cb.on_set_app_volume(ctx, active_app->pid, 0.75f);
    } else if (cmd == kCmdAppVol100 && active_app && cb.on_set_app_volume) {
        cb.on_set_app_volume(ctx, active_app->pid, 1.0f);
    } else if (cmd == kCmdAppRouteFollowSys && active_app && cb.on_set_app_route) {
        cb.on_set_app_route(ctx, active_app->pid, L"", active_app->app_identity_key.c_str());
    } else if (cmd >= kCmdAppRouteBase && cmd < kCmdAppRouteBase + visible_outputs.size() &&
               active_app && cb.on_set_app_route) {
        const auto* ep = visible_outputs[cmd - kCmdAppRouteBase];
        cb.on_set_app_route(ctx, active_app->pid, ep->id.c_str(), active_app->app_identity_key.c_str());
    } else if (cmd >= kCmdSysOutputBase && cmd < kCmdSysOutputBase + visible_outputs.size() &&
               cb.on_set_default_render) {
        const auto* ep = visible_outputs[cmd - kCmdSysOutputBase];
        cb.on_set_default_render(ctx, ep->id.c_str());
    } else if (cmd == kCmdMuteAllMics && cb.on_toggle_mute_all_mics) {
        cb.on_toggle_mute_all_mics(ctx);
    } else if (cmd == kCmdResetAllRoutes && cb.on_reset_all_routes) {
        cb.on_reset_all_routes(ctx);
    } else if (cmd == kCmdExportDiagnostics && cb.on_export_diagnostics) {
        cb.on_export_diagnostics(ctx);
    } else if (cmd == kCmdExit && cb.on_exit) {
        cb.on_exit(ctx);
    }
}

} // namespace sr::ui
