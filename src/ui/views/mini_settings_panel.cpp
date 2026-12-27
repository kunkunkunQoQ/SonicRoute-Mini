#include "views/mini_settings_panel.hpp"
#include "views/device_targets.hpp"

#include "sr_platform/i18n.hpp"
#include "views/quick_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#ifndef SR_MINI_VERSION_STRING
#define SR_MINI_VERSION_STRING "1.01"
#endif

namespace sr::ui {

namespace {

constexpr wchar_t  kMiniSettingsClass[] = L"SonicRouteMini_MiniSettingsPanel";
constexpr uint32_t kDefaultHotkeyMods   = MOD_CONTROL | MOD_ALT;
constexpr uint32_t kDefaultHotkeyVk     = VK_SPACE;

bool WideEqCI(std::wstring_view a, std::wstring_view b) noexcept {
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

bool IsHidden(const sr::platform::MiniConfig& cfg, std::wstring_view id) noexcept {
    for (const auto& h : cfg.hidden_device_ids) {
        if (WideEqCI(h, id)) return true;
    }
    return false;
}

std::wstring FindAlias(const sr::platform::MiniConfig& cfg, std::wstring_view id) {
    for (const auto& al : cfg.device_aliases) {
        if (WideEqCI(al.id, id) && !al.alias.empty()) return al.alias;
    }
    return {};
}

float QueryMonitorDpiForRect(RECT rc) noexcept {
    HMONITOR mon = ::MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    if (mon != nullptr) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        HMODULE shcore = ::GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (shcore != nullptr) {
            auto fn = reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(shcore, "GetDpiForMonitor"));
            UINT dx = 96, dy = 96;
            if (fn != nullptr && SUCCEEDED(fn(mon, 0, &dx, &dy)) && dx > 0) {
                return static_cast<float>(dx);
            }
        }
    }
    const UINT sys_dpi = ::GetDpiForSystem();
    return (sys_dpi > 0u) ? static_cast<float>(sys_dpi) : 96.0f;
}

std::wstring FormatHotkeyLabel(uint32_t mods, uint32_t vk) {
    if (vk == 0u) {
        return std::wstring(sr::platform::Tr(sr::platform::StrId::HotkeyNotSet));
    }
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT)     s += L"Alt+";
    if (mods & MOD_SHIFT)   s += L"Shift+";
    if (mods & MOD_WIN)     s += L"Win+";

    if (vk == VK_SPACE) {
        s += L"Space";
    } else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        s.push_back(static_cast<wchar_t>(vk));
    } else if (vk >= VK_F1 && vk <= VK_F24) {
        wchar_t buf[8]{};
        ::swprintf_s(buf, L"F%u", static_cast<unsigned>(vk - VK_F1 + 1));
        s += buf;
    } else {
        const UINT sc = ::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        const bool is_extended =
            vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END ||
            vk == VK_PRIOR  || vk == VK_NEXT   || vk == VK_LEFT || vk == VK_RIGHT ||
            vk == VK_UP     || vk == VK_DOWN   || vk == VK_DIVIDE || vk == VK_NUMLOCK ||
            vk == VK_RCONTROL || vk == VK_RMENU;
        const LONG lparam = static_cast<LONG>((sc << 16) | (is_extended ? (1u << 24) : 0u));
        wchar_t key_name[32]{};
        if (sc != 0 && ::GetKeyNameTextW(lparam, key_name, static_cast<int>(std::size(key_name))) > 0) {
            s += key_name;
        } else {
            wchar_t buf[16]{};
            ::swprintf_s(buf, L"0x%02X", static_cast<unsigned>(vk));
            s += buf;
        }
    }
    return s;
}

} // namespace

void MiniSettingsPanel::Bind(
    const sr::platform::AppPaths* paths,
    const MiniSettingsCallbacks&  cb,
    void*                         cb_ctx) noexcept {
    paths_  = paths;
    cb_     = cb;
    cb_ctx_ = cb_ctx;
}

void MiniSettingsPanel::SyncState(
    sr::audio::SnapshotPtr          snap,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal) noexcept {
    if (RenderTargetsChanged(snap_.Get(), snap.Get())) {
        if (inline_edit_.IsActive()) {
            inline_edit_.Commit();
        }
        hits_.Clear();
        has_pressed_ = false;
    }
    snap_ = std::move(snap);
    cfg_  = cfg;
    pal_  = pal;
    if (!dragging_opacity_) {
        optimistic_opacity_ = cfg.background_opacity;
    }
    InvalidateRender();
}

void MiniSettingsPanel::ApplyDevicesInitialFoldState(bool fresh_open) noexcept {
    if (!fresh_open) return;
    if (!cfg_.devices_first_open_done) {
        devices_expanded_            = true;
        cfg_.devices_first_open_done = true;
        if (cb_.on_devices_first_open_seen) {
            cb_.on_devices_first_open_seen(cb_ctx_);
        }
    } else {
        devices_expanded_ = false;
    }
}

RECT MiniSettingsPanel::SolveLeftDockRect(RECT anchor_px, float mon_dpi) const noexcept {
    // Strictly dock on the LEFT of QuickPanel with exact pixel-for-pixel height & top alignment.
    HMONITOR mon = ::MonitorFromRect(&anchor_px, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work_px{ 0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN) };
    if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
        work_px = mi.rcWork;
    }

    const float s          = std::max(0.5f, mon_dpi / 96.0f);
    const int   gap_px     = std::max(2, static_cast<int>(std::lround(kDockGapDip * s)));
    const int   work_w_px  = std::max(240, static_cast<int>(work_px.right - work_px.left));
    const int   work_h_px  = std::max(160, static_cast<int>(work_px.bottom - work_px.top));
    const int   width_px   = std::max(220, std::min(static_cast<int>(std::lround(kPanelWidthDip * s)),
                                                    static_cast<int>(std::lround(static_cast<float>(work_w_px) * 0.75f))));
    const int   owner_h_px = std::max(160, static_cast<int>(anchor_px.bottom - anchor_px.top));

    const int rh = std::min(owner_h_px, work_h_px);
    const int ry = std::clamp(
        static_cast<int>(anchor_px.top),
        static_cast<int>(work_px.top),
        std::max(static_cast<int>(work_px.top), static_cast<int>(work_px.bottom) - rh));

    // Always dock on LEFT of QuickPanel (never above). Only if QuickPanel itself was dragged
    // against the monitor's far-left edge (leaving no room on the left), avoid overlapping it by
    // falling back to the right side if room exists, otherwise clamp inside work area.
    const int desired_x = static_cast<int>(anchor_px.left) - gap_px - width_px;
    int rx = desired_x;
    if (desired_x < static_cast<int>(work_px.left)) {
        const int right_x = static_cast<int>(anchor_px.right) + gap_px;
        if (right_x + width_px <= static_cast<int>(work_px.right)) {
            rx = right_x;
        } else {
            rx = static_cast<int>(work_px.left);
        }
    }
    return RECT{ rx, ry, rx + width_px, ry + rh };
}

void MiniSettingsPanel::ShowDockedLeftOf(
    HINSTANCE                       hinst,
    HWND                            tray_host_hwnd,
    UINT                            dismiss_msg,
    GpuContext&                     gpu,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal,
    RECT                            quick_panel_screen_px,
    bool                            activate) noexcept {
    const bool fresh_open = !visible_;
    hinst_              = hinst;
    cfg_                = cfg;
    pal_                = pal;
    optimistic_opacity_ = cfg.background_opacity;

    const auto backdrop_pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
    if (!EnsureCreated(hinst, tray_host_hwnd, dismiss_msg, kMiniSettingsClass, gpu, pal.dark, backdrop_pref, pal.high_contrast, cfg.background_opacity)) {
        return;
    }

    ApplyDevicesInitialFoldState(fresh_open);

    const float mon_dpi = QueryMonitorDpiForRect(quick_panel_screen_px);
    dpi_ = mon_dpi;
    const RECT rc = SolveLeftDockRect(quick_panel_screen_px, mon_dpi);
    pal_ = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, backdrop_.backdrop_active, cfg.background_opacity, backdrop_.provides_window_fill);
    const float slide_dx = (rc.left < quick_panel_screen_px.left) ? 12.0f : -12.0f;
    ShowAnimated(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, slide_dx, 0.0f, 175.0f, activate);
}

void MiniSettingsPanel::ShowStandalone(
    HINSTANCE                       hinst,
    HWND                            tray_host_hwnd,
    UINT                            dismiss_msg,
    GpuContext&                     gpu,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal,
    POINT                           tray_hint_pt,
    bool                            has_tray_rect,
    RECT                            tray_icon_rect,
    bool                            activate) noexcept {
    const bool fresh_open = !visible_;
    hinst_              = hinst;
    cfg_                = cfg;
    pal_                = pal;
    optimistic_opacity_ = cfg.background_opacity;

    const auto backdrop_pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
    if (!EnsureCreated(hinst, tray_host_hwnd, dismiss_msg, kMiniSettingsClass, gpu, pal.dark, backdrop_pref, pal.high_contrast, cfg.background_opacity)) {
        return;
    }

    ApplyDevicesInitialFoldState(fresh_open);

    const float h_dip = std::clamp(static_cast<float>(cfg.panel_height_dip), QuickPanel::kMinHeightDip, QuickPanel::kMaxHeightDip);
    float mon_dpi = 96.0f;
    const RECT rc = ComputeTaskbarAnchoredRect(
        tray_hint_pt,
        has_tray_rect,
        tray_icon_rect,
        kPanelWidthDip,
        h_dip,
        0,
        -1,
        -1,
        &mon_dpi);
    dpi_ = mon_dpi;
    pal_ = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, backdrop_.backdrop_active, cfg.background_opacity, backdrop_.provides_window_fill);
    ShowAnimated(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, 0.0f, 16.0f, 185.0f, activate);
}

void MiniSettingsPanel::RepositionDockedLeftOf(RECT quick_panel_screen_px) noexcept {
    if (!visible_ || hwnd_ == nullptr) return;
    if (inline_edit_.IsActive()) inline_edit_.Commit();
    const float mon_dpi = QueryMonitorDpiForRect(quick_panel_screen_px);
    dpi_ = mon_dpi;
    const RECT rc = SolveLeftDockRect(quick_panel_screen_px, mon_dpi);

    const RECT cur = RestingScreenRect();
    if (cur.left == rc.left && cur.top == rc.top && cur.right == rc.right && cur.bottom == rc.bottom) {
        return;
    }
    MoveResize(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
    (void)RenderIfNeeded(true, false);
}

void MiniSettingsPanel::OnRender(PanelSurface& surf, GpuContext& gpu) noexcept {
    using sr::platform::StrId;
    using sr::platform::Tr;

    hits_.Clear();
    hits_.Reserve(128);
    row_device_ids_.clear();
    row_edit_rects_.clear();

    const float w      = WidthDip();
    const float h      = HeightDip();
    const float radius = backdrop_.rounded_by_dwm ? 0.0f : 12.0f;

    DrawRoundedSurface(surf, RectF{ 0.0f, 0.0f, w, h }, radius, pal_.window_bg, pal_.border, 1.0f);

    const float pad_x = 14.0f;

    // Pure independent Mini Settings header (zero tab switcher): Settings icon + "迷你设置" + Close X
    {
        const RectF close_rc{ w - pad_x - 26.0f, 7.0f, 26.0f, 26.0f };
        hits_.Add(close_rc, HitKind::HeaderClose);
        DrawGhostIconButton(
            surf,
            gpu,
            pal_,
            close_rc,
            IconGlyph::Close,
            pal_.text_secondary,
            has_hover_ && hover_item_.kind == HitKind::HeaderClose,
            has_pressed_ && pressed_item_.kind == HitKind::HeaderClose,
            false,
            6.0f,
            13.0f);

        DrawVectorIcon(
            surf,
            gpu,
            RectF{ pad_x, 12.5f, 15.0f, 15.0f },
            IconGlyph::Settings,
            pal_.accent,
            1.8f);

        const std::wstring_view title = Tr(StrId::TabMiniSettings);
        const RectF title_rc{ pad_x + 22.0f, 8.0f, std::max(40.0f, close_rc.x - (pad_x + 28.0f)), 24.0f };
        DrawTextEllipsis(surf, gpu, title_rc, title, pal_.text_primary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);

        DrawRoundedSurface(surf, RectF{ pad_x, kHeaderHDip - 1.0f, w - pad_x * 2.0f, 1.0f }, 0.0f, pal_.border.WithAlphaFraction(0.7f));
    }

    constexpr float kStickyFooterH = 42.0f;
    viewport_rc_ = RectF{ pad_x, kHeaderHDip + 8.0f, w - pad_x * 2.0f, std::max(40.0f, h - (kHeaderHDip + 8.0f) - (kStickyFooterH + 4.0f)) };

    RenderSettingsContent(surf, gpu, viewport_rc_);

    if (content_h_ > viewport_rc_.h + 0.5f) {
        // Place slim scrollbar in the right outer margin (w-11..w-2) so cards keep full symmetric width
        const RectF sb_rc{ w - 11.0f, viewport_rc_.y + 2.0f, 9.0f, viewport_rc_.h - 4.0f };
        hits_.Add(sb_rc, HitKind::ScrollbarTrack);
        DrawScrollbar(
            surf,
            pal_,
            sb_rc,
            content_h_,
            viewport_rc_.h,
            scroll_y_,
            has_hover_ && hover_item_.kind == HitKind::ScrollbarTrack,
            scrollbar_drag_);
    }

    RenderStickyFooter(surf, gpu, RectF{ 0.0f, h - kStickyFooterH, w, kStickyFooterH });
}

void MiniSettingsPanel::RenderStickyFooter(PanelSurface& surf, GpuContext& gpu, RectF footer_rc) noexcept {
    using sr::platform::StrId;
    using sr::platform::Tr;

    hits_.Add(footer_rc, HitKind::None);
    DrawRoundedSurface(surf, RectF{ footer_rc.x + 1.0f, footer_rc.y, footer_rc.w - 2.0f, footer_rc.h - 1.0f },
                       0.0f, pal_.surface_card_alpha);
    DrawRoundedSurface(surf, RectF{ footer_rc.x + 1.0f, footer_rc.y, footer_rc.w - 2.0f, 1.0f },
                       0.0f, pal_.border);

    const float pad_x = 14.0f;
    const float cy    = footer_rc.CenterY();

    float rx = footer_rc.Right() - pad_x;

    const std::wstring_view exit_lbl = Tr(StrId::TrayMenuExit);
    const float exit_w = std::clamp(MeasureSecondaryButtonWidth(gpu, exit_lbl, 11.5f, true, false, 62.0f), 62.0f, 92.0f);
    const RectF exit_rc{ rx - exit_w, cy - 13.0f, exit_w, 26.0f };
    hits_.Add(exit_rc, HitKind::SettingExit);
    DrawSecondaryButton(surf, gpu, pal_, exit_rc, exit_lbl, IconGlyph::Power, false,
                        has_hover_ && hover_item_.kind == HitKind::SettingExit,
                        has_pressed_ && pressed_item_.kind == HitKind::SettingExit,
                        true, true, 6.0f, 11.5f);
    rx = exit_rc.x - 6.0f;

    const std::wstring_view rst_lbl = Tr(StrId::ResetRoutesShort);
    const float rst_w = std::clamp(MeasureSecondaryButtonWidth(gpu, rst_lbl, 11.5f, true, false, 80.0f), 80.0f, 124.0f);
    const RectF rst_rc{ rx - rst_w, cy - 13.0f, rst_w, 26.0f };
    hits_.Add(rst_rc, HitKind::SettingResetAllRoutes);
    DrawSecondaryButton(surf, gpu, pal_, rst_rc, rst_lbl, IconGlyph::Refresh, false,
                        has_hover_ && hover_item_.kind == HitKind::SettingResetAllRoutes,
                        has_pressed_ && pressed_item_.kind == HitKind::SettingResetAllRoutes,
                        false, true, 6.0f, 11.5f);
    rx = rst_rc.x - 6.0f;

    const RectF dir_rc{ rx - 26.0f, cy - 13.0f, 26.0f, 26.0f };
    hits_.Add(dir_rc, HitKind::SettingOpenDataDir);
    DrawGhostIconButton(surf, gpu, pal_, dir_rc, IconGlyph::Folder, pal_.text_secondary,
                        has_hover_ && hover_item_.kind == HitKind::SettingOpenDataDir,
                        has_pressed_ && pressed_item_.kind == HitKind::SettingOpenDataDir,
                        false, 6.0f, 14.0f);

    const std::wstring ver = L"v" + sr::platform::Utf8ToWide(SR_MINI_VERSION_STRING);
    const float ver_w = std::ceil(MeasureTextWidthDip(gpu, ver, 11.0f)) + 4.0f;
    const float left_avail = std::max(24.0f, dir_rc.x - (footer_rc.x + pad_x) - 8.0f);
    const RectF ver_rc{ footer_rc.x + pad_x, cy - 10.0f, std::min(ver_w, left_avail), 20.0f };
    DrawTextEllipsis(surf, gpu, ver_rc, ver, pal_.text_secondary, 11.0f);

    if (paths_ && paths_->mode == sr::platform::DataDirMode::Portable) {
        const std::wstring_view port_lbl = Tr(StrId::PortableModeBadge);
        const float pw = std::ceil(MeasureTextWidthDip(gpu, port_lbl, 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 14.0f;
        if (ver_rc.Right() + 5.0f + pw <= dir_rc.x - 6.0f) {
            const RectF prc{ ver_rc.Right() + 5.0f, cy - 8.5f, pw, 17.0f };
            DrawBadge(surf, gpu, pal_, prc, port_lbl, pal_.surface_alt, pal_.text_secondary, 9.5f);
        }
    }
}

void MiniSettingsPanel::RenderSettingsContent(PanelSurface& surf, GpuContext& gpu, RectF view_rc) noexcept {
    using sr::platform::StrId;
    using sr::platform::Tr;

    viewport_rc_ = view_rc;
    // Scrollbar sits in the outer right margin so cards always retain full symmetric width
    const float row_w = view_rc.w;

    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx) return;
    ctx->PushAxisAlignedClip(view_rc.ToD2D(), D2D1_ANTIALIAS_MODE_ALIASED);
    hits_.PushClip(view_rc);

    float y = view_rc.y - scroll_y_;
    const float start_y = y;
    const UiColor sep_col = pal_.border.WithAlphaFraction(0.75f);

    auto draw_group_label = [&](IconGlyph ico, StrId title) {
        const RectF hdr{ view_rc.x + 2.0f, y, row_w - 4.0f, 20.0f };
        if (hdr.Bottom() >= view_rc.y && hdr.y <= view_rc.Bottom()) {
            DrawVectorIcon(surf, gpu, RectF{ hdr.x, hdr.CenterY() - 6.5f, 13.0f, 13.0f }, ico, pal_.accent, 1.8f);
            DrawTextEllipsis(surf, gpu, RectF{ hdr.x + 19.0f, hdr.y, std::max(10.0f, hdr.w - 19.0f), hdr.h },
                             Tr(title), pal_.text_secondary, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        }
        y += 24.0f;
    };

    auto draw_hairline = [&](float x, float ly, float w) {
        if (ly >= view_rc.y - 2.0f && ly <= view_rc.Bottom() + 2.0f) {
            DrawRoundedSurface(surf, RectF{ x + 1.0f, ly, std::max(1.0f, w - 2.0f), 1.0f }, 0.0f, sep_col);
        }
    };

    auto draw_row_hover = [&](RectF r, bool hovered) {
        if (hovered && r.Bottom() >= view_rc.y && r.y <= view_rc.Bottom()) {
            DrawRoundedSurface(surf, r.Inset(2.0f, 1.5f), 8.0f, pal_.nav_hover);
        }
    };

    // ==================== Group 1: Collapsible Playback Devices (Plan A) ====================
    {
        size_t total_devs   = 0;
        size_t visible_devs = 0;
        float  dev_rows_h   = 0.0f;
        if (snap_) {
            total_devs = snap_->render_endpoints.size();
            for (const auto& ep : snap_->render_endpoints) {
                if (!IsHidden(cfg_, ep.id)) ++visible_devs;
                const bool is_editing = inline_edit_.IsActive() && WideEqCI(inline_edit_.ActiveDeviceId(), ep.id);
                const bool has_alias  = !FindAlias(cfg_, ep.id).empty();
                dev_rows_h += (has_alias && !is_editing) ? 44.0f : 36.0f;
            }
        }
        const bool has_hidden = !cfg_.hidden_device_ids.empty();
        constexpr float kDevHdrH    = 40.0f;
        constexpr float kDevHintH   = 22.0f;
        constexpr float kHiddenBarH = 34.0f;

        float card_h = kDevHdrH;
        if (devices_expanded_) {
            card_h += 1.0f + kDevHintH + (total_devs > 0 ? dev_rows_h : 32.0f) + (has_hidden ? kHiddenBarH : 4.0f);
        }

        const RectF card{ view_rc.x, y, row_w, card_h };
        y += card_h + 10.0f;

        if (card.Bottom() >= view_rc.y && card.y <= view_rc.Bottom()) {
            DrawRoundedSurface(surf, card, 10.0f, pal_.surface_bg_alpha, pal_.border, 1.0f);

            const RectF hdr_rc{ card.x, card.y, card.w, kDevHdrH };
            hits_.Add(hdr_rc, HitKind::ToggleDevicesSection);
            const bool hdr_hov = has_hover_ && hover_item_.kind == HitKind::ToggleDevicesSection;
            draw_row_hover(hdr_rc, hdr_hov);

            const RectF chev_rc{ hdr_rc.Right() - 24.0f, hdr_rc.CenterY() - 6.0f, 12.0f, 12.0f };
            DrawVectorIcon(surf, gpu, chev_rc, IconGlyph::ChevronDown,
                           devices_expanded_ ? pal_.accent : pal_.text_secondary,
                           1.8f, devices_expanded_ ? 180.0f : 0.0f);

            wchar_t cnt_buf[48]{};
            (void)sr::platform::FormatStr(cnt_buf, std::size(cnt_buf), StrId::SettingDevicesShownFormat,
                                          static_cast<unsigned>(visible_devs), static_cast<unsigned>(total_devs));
            const float pill_w = std::clamp(std::ceil(MeasureTextWidthDip(gpu, cnt_buf, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 16.0f, 52.0f, 116.0f);
            const RectF pill_rc{ chev_rc.x - 8.0f - pill_w, hdr_rc.CenterY() - 9.5f, pill_w, 19.0f };
            const UiColor active_badge_fg = pal_.dark ? pal_.text_primary : pal_.accent;
            DrawBadge(surf, gpu, pal_, pill_rc, cnt_buf,
                      devices_expanded_ ? pal_.nav_selected : pal_.surface_alt,
                      devices_expanded_ ? active_badge_fg : pal_.text_secondary, 10.5f);

            DrawVectorIcon(surf, gpu, RectF{ hdr_rc.x + 12.0f, hdr_rc.CenterY() - 7.0f, 14.0f, 14.0f },
                           IconGlyph::Headphones, pal_.accent, 1.8f);
            DrawTextEllipsis(surf, gpu,
                             RectF{ hdr_rc.x + 32.0f, hdr_rc.y, std::max(40.0f, pill_rc.x - hdr_rc.x - 38.0f), hdr_rc.h },
                             Tr(StrId::SettingSelectDevices), pal_.text_primary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);

            if (devices_expanded_) {
                float dy = card.y + kDevHdrH;
                draw_hairline(card.x, dy, card.w);
                dy += 1.0f;

                DrawTextEllipsis(surf, gpu, RectF{ card.x + 12.0f, dy, card.w - 24.0f, kDevHintH },
                                 Tr(StrId::SettingDevicesManageHint), pal_.text_secondary, 10.0f);
                dy += kDevHintH;

                if (!snap_ || snap_->render_endpoints.empty()) {
                    DrawTextEllipsis(surf, gpu, RectF{ card.x + 12.0f, dy, card.w - 24.0f, 28.0f },
                                     Tr(StrId::NoDevicesAvailable), pal_.text_secondary, 11.5f);
                } else {
                    const std::wstring_view def_badge = Tr(StrId::CurrentDefaultBadge);
                    const float badge_w = std::clamp(std::ceil(MeasureTextWidthDip(gpu, def_badge, 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 14.0f, 36.0f, 64.0f);

                    for (size_t idx = 0; idx < snap_->render_endpoints.size(); ++idx) {
                        const auto& ep = snap_->render_endpoints[idx];
                        const uint32_t row_id = static_cast<uint32_t>(row_device_ids_.size());
                        row_device_ids_.push_back(ep.id);

                        const bool visible    = !IsHidden(cfg_, ep.id);
                        const bool is_def     = ep.is_default_multimedia || ep.is_default_console;
                        const std::wstring alias = FindAlias(cfg_, ep.id);
                        const bool has_alias  = !alias.empty();
                        const bool is_editing = inline_edit_.IsActive() && WideEqCI(inline_edit_.ActiveDeviceId(), ep.id);
                        const float rh        = (has_alias && !is_editing) ? 44.0f : 36.0f;

                        draw_hairline(card.x + 10.0f, dy, card.w - 20.0f);

                        const float mid_y = dy + rh * 0.5f;

                        const RectF chk_hit{ card.x + 6.0f, mid_y - 14.0f, 28.0f, 28.0f };
                        const RectF chk_box{ chk_hit.CenterX() - 9.0f, chk_hit.CenterY() - 9.0f, 18.0f, 18.0f };
                        hits_.Add(chk_hit, HitKind::DeviceToggleHide, row_id);
                        DrawCheckBoxBox(surf, gpu, pal_, chk_box, visible,
                                        has_hover_ && hover_item_.kind == HitKind::DeviceToggleHide && hover_item_.id == row_id);

                        float right_x = card.Right() - 8.0f;
                        const RectF ren_rc{ right_x - 24.0f, mid_y - 12.0f, 24.0f, 24.0f };
                        hits_.Add(ren_rc, HitKind::DeviceRename, row_id);
                        DrawGhostIconButton(surf, gpu, pal_, ren_rc, IconGlyph::Edit,
                                            is_editing ? pal_.accent : pal_.text_secondary,
                                            has_hover_ && hover_item_.kind == HitKind::DeviceRename && hover_item_.id == row_id,
                                            false, is_editing, 5.0f, 13.0f);
                        right_x = ren_rc.x - 2.0f;

                        if (has_alias && !is_editing) {
                            const RectF clr_rc{ right_x - 24.0f, mid_y - 12.0f, 24.0f, 24.0f };
                            hits_.Add(clr_rc, HitKind::DeviceClearAlias, row_id);
                            DrawGhostIconButton(surf, gpu, pal_, clr_rc, IconGlyph::Refresh, pal_.accent,
                                                has_hover_ && hover_item_.kind == HitKind::DeviceClearAlias && hover_item_.id == row_id,
                                                false, false, 5.0f, 13.0f);
                            right_x = clr_rc.x - 2.0f;
                        }

                        const RectF edit_rc{ chk_hit.Right() + 4.0f, mid_y - 14.0f, std::max(80.0f, right_x - (chk_hit.Right() + 4.0f) - 2.0f), 28.0f };
                        row_edit_rects_.push_back(edit_rc);

                        if (is_def && !is_editing) {
                            const RectF brc{ right_x - badge_w - 2.0f, mid_y - 8.5f, badge_w, 17.0f };
                            DrawBadge(surf, gpu, pal_, brc, def_badge, pal_.nav_selected,
                                      pal_.dark ? pal_.text_primary : pal_.accent, 9.5f);
                            right_x = brc.x - 4.0f;
                        }

                        const RectF name_rc{ chk_hit.Right() + 4.0f, dy + 3.0f, std::max(24.0f, right_x - (chk_hit.Right() + 4.0f)), rh - 6.0f };
                        if (!is_editing) {
                            hits_.Add(name_rc, HitKind::DeviceSetDefault, row_id);
                            const bool nhov = has_hover_ && hover_item_.kind == HitKind::DeviceSetDefault && hover_item_.id == row_id;
                            const UiColor main_ink = !visible ? pal_.text_secondary : (nhov ? pal_.accent : pal_.text_primary);
                            if (has_alias) {
                                DrawTextEllipsis(surf, gpu, RectF{ name_rc.x, dy + 5.0f, name_rc.w, 18.0f },
                                                 alias, main_ink, 12.0f,
                                                 is_def ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
                                wchar_t orig_buf[160]{};
                                (void)sr::platform::FormatStr(orig_buf, std::size(orig_buf), StrId::OriginalNamePrefixFormat, ep.friendly_name.c_str());
                                DrawTextEllipsis(surf, gpu, RectF{ name_rc.x, dy + 23.0f, name_rc.w, 15.0f },
                                                 orig_buf, pal_.text_secondary, 10.0f);
                            } else {
                                DrawTextEllipsis(surf, gpu, name_rc, ep.friendly_name, main_ink, 12.0f,
                                                 is_def ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL);
                            }
                        }

                        dy += rh;
                    }
                }

                if (has_hidden) {
                    draw_hairline(card.x, dy, card.w);
                    const RectF hbar{ card.x, dy, card.w, kHiddenBarH };
                    wchar_t hbuf[48]{};
                    (void)sr::platform::FormatStr(hbuf, std::size(hbuf), StrId::HiddenDevicesCountFormat,
                                                  static_cast<unsigned>(cfg_.hidden_device_ids.size()));
                    const std::wstring_view show_lbl = Tr(StrId::ShowAllShort);
                    const float btn_w = std::clamp(MeasureSecondaryButtonWidth(gpu, show_lbl, 11.0f, false, false, 58.0f), 58.0f, 100.0f);
                    const RectF btn_rc{ hbar.Right() - 10.0f - btn_w, hbar.CenterY() - 11.5f, btn_w, 23.0f };
                    hits_.Add(btn_rc, HitKind::ShowAllHidden);
                    DrawTextEllipsis(surf, gpu, RectF{ hbar.x + 12.0f, hbar.y, std::max(20.0f, btn_rc.x - hbar.x - 18.0f), hbar.h },
                                     hbuf, pal_.text_secondary, 11.0f);
                    DrawSecondaryButton(surf, gpu, pal_, btn_rc, show_lbl, IconGlyph::Count, false,
                                        has_hover_ && hover_item_.kind == HitKind::ShowAllHidden, false, false, true, 5.0f, 11.0f);
                }
            }
        }
    }

    // ==================== Group 2: Quick Panel & Interaction (Grouped Card) ====================
    draw_group_label(IconGlyph::Sliders, StrId::SettingsBehaviorGroup);
    {
        constexpr float kPosH    = 46.0f;
        constexpr float kHkH     = 62.0f;
        constexpr float kRowStyH = 42.0f;
        constexpr float kPeakH   = 42.0f;
        const float card_h = kPosH + kHkH + kRowStyH + kPeakH;
        const RectF card{ view_rc.x, y, row_w, card_h };
        y += card_h + 10.0f;

        if (card.Bottom() >= view_rc.y && card.y <= view_rc.Bottom()) {
            DrawRoundedSurface(surf, card, 10.0f, pal_.surface_bg_alpha, pal_.border, 1.0f);
            float ry = card.y;

            // 2a. Quick Panel Position
            {
                const RectF r{ card.x, ry, card.w, kPosH };
                const std::wstring_view adj_lbl = Tr(StrId::PosAdjust);
                const std::wstring_view rst_lbl = Tr(StrId::Reset);
                const float rst_w = std::clamp(MeasureSecondaryButtonWidth(gpu, rst_lbl, 11.0f, false, false, 44.0f), 44.0f, 64.0f);
                const float adj_w = std::clamp(MeasureSecondaryButtonWidth(gpu, adj_lbl, 11.0f, true, false, 78.0f), 78.0f, 126.0f);
                const RectF rst_rc{ r.Right() - 10.0f - rst_w, r.CenterY() - 13.0f, rst_w, 26.0f };
                const RectF adj_rc{ rst_rc.x - 5.0f - adj_w, r.CenterY() - 13.0f, adj_w, 26.0f };
                hits_.Add(adj_rc, HitKind::SettingAdjustPos);
                hits_.Add(rst_rc, HitKind::SettingResetPos);

                const float tw = std::max(40.0f, adj_rc.x - (r.x + 12.0f) - 8.0f);
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y + 6.0f, tw, 18.0f },
                                 Tr(StrId::SettingPanelPosition), pal_.text_primary, 12.5f);
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y + 24.0f, tw, 15.0f },
                                 Tr(cfg_.pos_mode == 1 ? StrId::PosCustom : StrId::PosSmartTray),
                                 pal_.text_secondary, 10.0f);

                DrawSecondaryButton(surf, gpu, pal_, adj_rc, adj_lbl, IconGlyph::Position, false,
                                    has_hover_ && hover_item_.kind == HitKind::SettingAdjustPos,
                                    has_pressed_ && pressed_item_.kind == HitKind::SettingAdjustPos, false, true, 6.0f, 11.0f);
                DrawSecondaryButton(surf, gpu, pal_, rst_rc, rst_lbl, IconGlyph::Count, false,
                                    has_hover_ && hover_item_.kind == HitKind::SettingResetPos,
                                    has_pressed_ && pressed_item_.kind == HitKind::SettingResetPos, false, true, 6.0f, 11.0f);
                ry += kPosH;
            }

            // 2b. Global Hotkey
            draw_hairline(card.x, ry, card.w);
            {
                const RectF r{ card.x, ry, card.w, kHkH };
                const std::wstring_view def_lbl = Tr(StrId::Default);
                const std::wstring_view clr_lbl = Tr(StrId::HotkeyClear);
                const float clr_w = std::clamp(MeasureSecondaryButtonWidth(gpu, clr_lbl, 10.5f, false, false, 44.0f), 44.0f, 64.0f);
                const float def_w = std::clamp(MeasureSecondaryButtonWidth(gpu, def_lbl, 10.5f, false, false, 44.0f), 44.0f, 68.0f);
                const RectF clr_rc{ r.Right() - 10.0f - clr_w, r.y + 6.0f, clr_w, 22.0f };
                const RectF def_rc{ clr_rc.x - 5.0f - def_w, r.y + 6.0f, def_w, 22.0f };
                const RectF rec_rc{ r.x + 12.0f, r.y + 31.0f, r.w - 22.0f, 25.0f };
                hits_.Add(def_rc, HitKind::SettingHotkeyDefault);
                hits_.Add(clr_rc, HitKind::SettingHotkeyClear);
                hits_.Add(rec_rc, HitKind::SettingHotkeyRecord);

                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y + 7.0f, std::max(40.0f, def_rc.x - r.x - 18.0f), 20.0f },
                                 Tr(StrId::SettingHotkey), pal_.text_primary, 12.5f);
                DrawSecondaryButton(surf, gpu, pal_, def_rc, def_lbl, IconGlyph::Count, false,
                                    has_hover_ && hover_item_.kind == HitKind::SettingHotkeyDefault, false, false, true, 5.0f, 10.5f);
                DrawSecondaryButton(surf, gpu, pal_, clr_rc, clr_lbl, IconGlyph::Count, false,
                                    has_hover_ && hover_item_.kind == HitKind::SettingHotkeyClear, false, false, true, 5.0f, 10.5f);

                const std::wstring hk_text = recording_hotkey_
                    ? std::wstring(Tr(StrId::HotkeyPressKeys))
                    : FormatHotkeyLabel(cfg_.hotkey_mods, cfg_.hotkey_vk);
                DrawSecondaryButton(surf, gpu, pal_, rec_rc, hk_text, IconGlyph::Count, recording_hotkey_,
                                    has_hover_ && hover_item_.kind == HitKind::SettingHotkeyRecord, false, false, true, 6.0f, 11.5f);
                ry += kHkH;
            }

            // 2c. Row Style
            draw_hairline(card.x, ry, card.w);
            {
                const RectF r{ card.x, ry, card.w, kRowStyH };
                const RectF seg_rc{ r.Right() - 10.0f - 134.0f, r.CenterY() - 13.0f, 134.0f, 26.0f };
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y, std::max(40.0f, seg_rc.x - r.x - 18.0f), r.h },
                                 Tr(StrId::SettingRowStyle), pal_.text_primary, 12.5f);
                const std::wstring_view row_opts[2] = { Tr(StrId::RowStyleCompact), Tr(StrId::RowStyleClassic) };
                const int row_sel = (cfg_.row_style == 1) ? 0 : 1;
                const int hov = (has_hover_ && hover_item_.kind == HitKind::SettingChoice &&
                                 hover_item_.id == static_cast<uint32_t>(SettingChoiceId::RowStyle)) ? hover_item_.sub_id : -1;
                DrawSegmentedSwitch(surf, gpu, pal_, seg_rc, row_opts, 2, row_sel, static_cast<float>(row_sel), hov,
                                    hits_, HitKind::SettingChoice, static_cast<uint32_t>(SettingChoiceId::RowStyle), true, 11.0f);
                ry += kRowStyH;
            }

            // 2d. Peak Meter toggle
            draw_hairline(card.x, ry, card.w);
            {
                const RectF r{ card.x, ry, card.w, kPeakH };
                const auto tid = static_cast<uint32_t>(SettingToggleId::ShowPeakMeter);
                hits_.Add(r, HitKind::SettingToggle, tid);
                const bool hov = has_hover_ && hover_item_.kind == HitKind::SettingToggle && hover_item_.id == tid;
                draw_row_hover(r, hov);
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y, r.w - 64.0f, r.h },
                                 Tr(StrId::SettingShowPeakMeter), pal_.text_primary, 12.5f);
                DrawToggleSwitch(surf, pal_, RectF{ r.Right() - 48.0f, r.y, 38.0f, r.h }, cfg_.show_peak_meter, hov);
            }
        }
    }

    // ==================== Group 3: Appearance & System (Grouped Card) ====================
    draw_group_label(IconGlyph::Palette, StrId::SettingsAppearanceGroup);
    {
        constexpr float kThemeH   = 56.0f;
        constexpr float kAccentH  = 46.0f;
        constexpr float kBackH    = 56.0f;
        constexpr float kOpacityH = 44.0f;
        constexpr float kLangH    = 56.0f;
        constexpr float kAutoH    = 42.0f;
        const float card_h = kThemeH + kAccentH + kBackH + kOpacityH + kLangH + kAutoH;
        const RectF card{ view_rc.x, y, row_w, card_h };
        y += card_h + 10.0f;

        if (card.Bottom() >= view_rc.y && card.y <= view_rc.Bottom()) {
            DrawRoundedSurface(surf, card, 10.0f, pal_.surface_bg_alpha, pal_.border, 1.0f);
            float ry = card.y;

            auto draw_seg_row = [&](StrId label, SettingChoiceId cid, int cur, const StrId* opts, int count, float rh) {
                const RectF r{ card.x, ry, card.w, rh };
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y + 5.0f, r.w - 24.0f, 18.0f },
                                 Tr(label), pal_.text_primary, 12.0f);
                std::wstring_view lbls[5]{};
                for (int i = 0; i < count && i < 5; ++i) lbls[i] = Tr(opts[i]);
                const int hov = (has_hover_ && hover_item_.kind == HitKind::SettingChoice &&
                                 hover_item_.id == static_cast<uint32_t>(cid)) ? hover_item_.sub_id : -1;
                DrawSegmentedSwitch(surf, gpu, pal_, RectF{ r.x + 10.0f, r.y + 24.0f, r.w - 20.0f, 26.0f },
                                    lbls, count, cur, static_cast<float>(cur), hov,
                                    hits_, HitKind::SettingChoice, static_cast<uint32_t>(cid), true, 11.0f);
                ry += rh;
            };

            // 3a. Theme Mode
            const StrId theme_opts[3] = { StrId::ThemeSystem, StrId::ThemeLight, StrId::ThemeDark };
            draw_seg_row(StrId::SettingTheme, SettingChoiceId::Theme, cfg_.theme_mode, theme_opts, 3, kThemeH);

            // 3b. Accent Color (5 swatches)
            draw_hairline(card.x, ry, card.w);
            {
                const RectF r{ card.x, ry, card.w, kAccentH };
                const std::wstring_view acc_lbl = Tr(StrId::SettingAccent);
                const float lbl_w = std::clamp(std::ceil(MeasureTextWidthDip(gpu, acc_lbl, 12.5f)) + 4.0f, 48.0f, 82.0f);
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y, lbl_w, r.h },
                                 acc_lbl, pal_.text_primary, 12.5f);

                static constexpr StrId kAccentShortIds[5] = {
                    StrId::AccentBlue, StrId::AccentGreen, StrId::AccentRose, StrId::AccentAmber, StrId::AccentSystemShort
                };
                const std::wstring_view cur_name = Tr(kAccentShortIds[std::clamp(cfg_.accent_preset, 0, 4)]);
                const float name_w = std::clamp(std::ceil(MeasureTextWidthDip(gpu, cur_name, 11.0f)) + 6.0f, 36.0f, 58.0f);
                const RectF name_rc{ r.Right() - 10.0f - name_w, r.y, name_w, r.h };
                DrawTextEllipsis(surf, gpu, name_rc, cur_name, pal_.text_secondary, 11.0f,
                                 DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING);

                const float sw_diam = 22.0f;
                const float sw_gap  = 7.0f;
                const float sw_span = 5.0f * sw_diam + 4.0f * sw_gap;
                const float area_l  = r.x + 12.0f + lbl_w + 6.0f;
                const float area_r  = name_rc.x - 6.0f;
                float sx = area_l + std::max(0.0f, (area_r - area_l - sw_span) * 0.5f);
                const float cy = r.CenterY();

                for (int i = 0; i < 5; ++i) {
                    const RectF hit_rc{ sx - 2.0f, cy - 13.0f, sw_diam + 4.0f, 26.0f };
                    hits_.Add(hit_rc, HitKind::SettingChoice, static_cast<uint32_t>(SettingChoiceId::Accent), i);
                    const bool sel = (cfg_.accent_preset == i);
                    const bool hov = has_hover_ && hover_item_.kind == HitKind::SettingChoice &&
                                     hover_item_.id == static_cast<uint32_t>(SettingChoiceId::Accent) &&
                                     hover_item_.sub_id == i;
                    const UiColor col = ResolveAccentSwatchColor(i);
                    const float cx = sx + sw_diam * 0.5f;

                    if (sel || hov) {
                        const UiColor ring_col = sel ? col : pal_.text_secondary;
                        if (auto* b = surf.SolidBrush(ToD2DColor(ring_col))) {
                            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), b, sel ? 1.8f : 1.2f);
                        }
                    }
                    if (auto* b = surf.SolidBrush(ToD2DColor(col))) {
                        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.0f, 10.0f), b);
                    }
                    if (!sel) {
                        if (auto* b = surf.SolidBrush(ToD2DColor(pal_.text_secondary.WithAlphaFraction(0.35f)))) {
                            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.0f, 10.0f), b, 1.0f);
                        }
                    }
                    if (i == 4 && !sel) {
                        if (auto* b = surf.SolidBrush(ToD2DColor(UiColor{ 1.0f, 1.0f, 1.0f, 0.85f }))) {
                            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.0f, 5.0f), b, 1.5f);
                        }
                    }
                    if (sel) {
                        DrawVectorIcon(surf, gpu, RectF{ cx - 5.5f, cy - 5.5f, 11.0f, 11.0f },
                                       IconGlyph::Check, pal_.on_accent, 2.3f);
                    }
                    sx += sw_diam + sw_gap;
                }
                ry += kAccentH;
            }

            // 3c. Window Backdrop Material
            draw_hairline(card.x, ry, card.w);
            const StrId backdrop_opts[3] = { StrId::BackdropAcrylic, StrId::BackdropMica, StrId::BackdropSolid };
            draw_seg_row(StrId::SettingBackdrop, SettingChoiceId::Backdrop, cfg_.backdrop_mode, backdrop_opts, 3, kBackH);

            // 3d. Background Opacity Slider (0..100%, default 50%)
            draw_hairline(card.x, ry, card.w);
            {
                const RectF r{ card.x, ry, card.w, kOpacityH };
                const int eff_op = dragging_opacity_ ? optimistic_opacity_ : cfg_.background_opacity;

                const RectF badge_rc{ r.Right() - 10.0f - 46.0f, r.CenterY() - 12.0f, 46.0f, 24.0f };
                DrawRoundedSurface(surf, badge_rc, 6.0f, pal_.surface_alt, pal_.border, 1.0f);
                wchar_t op_buf[16]{};
                ::swprintf_s(op_buf, L"%d%%", eff_op);
                DrawTextEllipsis(surf, gpu, badge_rc, op_buf, pal_.text_primary, 11.5f,
                                 DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
                                 DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);

                const std::wstring_view op_lbl = Tr(StrId::SettingOpacity);
                const float lbl_w = std::clamp(std::ceil(MeasureTextWidthDip(gpu, op_lbl, 12.0f)) + 4.0f, 76.0f, 122.0f);
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y, lbl_w, r.h },
                                 op_lbl, pal_.text_primary, 12.0f);

                const float sl_x = r.x + 12.0f + lbl_w + 6.0f;
                const RectF sl_rc{ sl_x, r.CenterY() - 15.0f, std::max(54.0f, badge_rc.x - 8.0f - sl_x), 30.0f };
                opacity_slider_rc_ = sl_rc;
                hits_.Add(sl_rc, HitKind::SettingOpacitySlider);
                DrawVolumeSlider(
                    surf,
                    pal_,
                    sl_rc,
                    static_cast<float>(eff_op) / 100.0f,
                    0.0f,
                    false,
                    false,
                    has_hover_ && hover_item_.kind == HitKind::SettingOpacitySlider,
                    dragging_opacity_,
                    true,
                    true);

                ry += kOpacityH;
            }

            // 3e. Language
            draw_hairline(card.x, ry, card.w);
            const int lang_idx = (cfg_.language == "zh-CN") ? 1 : ((cfg_.language == "en-US") ? 2 : 0);
            const StrId lang_opts[3] = { StrId::LangAuto, StrId::LangZhCn, StrId::LangEnUs };
            draw_seg_row(StrId::SettingLanguage, SettingChoiceId::Language, lang_idx, lang_opts, 3, kLangH);

            // 3f. Launch on Startup
            draw_hairline(card.x, ry, card.w);
            {
                const RectF r{ card.x, ry, card.w, kAutoH };
                const auto tid = static_cast<uint32_t>(SettingToggleId::LaunchOnStartup);
                hits_.Add(r, HitKind::SettingToggle, tid);
                const bool hov = has_hover_ && hover_item_.kind == HitKind::SettingToggle && hover_item_.id == tid;
                draw_row_hover(r, hov);
                DrawTextEllipsis(surf, gpu, RectF{ r.x + 12.0f, r.y, r.w - 64.0f, r.h },
                                 Tr(StrId::SettingLaunchOnStartup), pal_.text_primary, 12.5f);
                DrawToggleSwitch(surf, pal_, RectF{ r.Right() - 48.0f, r.y, 38.0f, r.h }, cfg_.launch_on_startup, hov);
            }
        }
    }

    hits_.PopClip();
    ctx->PopAxisAlignedClip();

    content_h_ = (y - start_y) + 4.0f;
    const float clamped_scroll = std::clamp(scroll_y_, 0.0f, std::max(0.0f, content_h_ - view_rc.h));
    if (std::fabs(clamped_scroll - scroll_y_) > 0.5f) {
        scroll_y_ = clamped_scroll;
        InvalidateRender();
    } else {
        scroll_y_ = clamped_scroll;
    }
}

void MiniSettingsPanel::OnHidePanel() noexcept {
    SetRecordingHotkey(false);
    swallow_next_syschar_ = false;
    inline_edit_dev_on_down_.clear();
    inline_edit_.Cancel();
    dragging_opacity_ = false;
    scrollbar_drag_   = false;
    has_pressed_      = false;
    has_hover_        = false;
}

void MiniSettingsPanel::SetRecordingHotkey(bool active) noexcept {
    if (recording_hotkey_ == active) {
        return;
    }
    recording_hotkey_ = active;
    if (!active) {
        swallow_next_syschar_ = false;
    }
    if (cb_.on_hotkey_recording_changed) {
        cb_.on_hotkey_recording_changed(cb_ctx_, active);
    }
}

void MiniSettingsPanel::DispatchOpacityDrag(float x_dip) noexcept {
    const float frac = VolumeSliderValueFromX(opacity_slider_rc_, x_dip, true);
    const int pct = std::clamp(static_cast<int>(std::lround(frac * 100.0f)), 0, 100);
    if (pct != optimistic_opacity_ || pct != cfg_.background_opacity) {
        optimistic_opacity_     = pct;
        cfg_.background_opacity = pct;
        if (cb_.on_setting_opacity) {
            cb_.on_setting_opacity(cb_ctx_, pct);
        }
        InvalidateRender();
    }
}

void MiniSettingsPanel::OnPointerMove(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    if (dragging_opacity_) {
        DispatchOpacityDrag(x_dip);
        return;
    }
    if (scrollbar_drag_) {
        const float max_s = std::max(0.0f, content_h_ - viewport_rc_.h);
        if (max_s > 0.0f && viewport_rc_.h > 1.0f) {
            const float track_h = std::max(1.0f, viewport_rc_.h - 4.0f);
            const float thumb_h = std::min(track_h, std::max(28.0f, track_h * (viewport_rc_.h / content_h_)));
            const float usable  = std::max(1.0f, track_h - thumb_h);
            const float frac    = std::clamp((y_dip - (viewport_rc_.y + 2.0f) - thumb_h * 0.5f) / usable, 0.0f, 1.0f);
            scroll_y_ = frac * max_s;
            InvalidateRender();
        }
        return;
    }

    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    const bool changed = (hit == nullptr) != (!has_hover_) || (hit != nullptr && !hit->SameTarget(hover_item_));
    if (changed) {
        if (hit) {
            hover_item_ = *hit;
            has_hover_  = true;
        } else {
            has_hover_ = false;
        }
        InvalidateRender();
    }
}

void MiniSettingsPanel::OnPointerLeave() noexcept {
    if (has_hover_) {
        has_hover_ = false;
        InvalidateRender();
    }
}

void MiniSettingsPanel::OnLButtonDown(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    inline_edit_dev_on_down_.clear();
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (!hit) return;

    if (hit->kind == HitKind::DeviceRename && inline_edit_.IsActive()) {
        // Remember which device was being edited before WM_KILLFOCUS closes inline_edit_,
        // so clicking the active row's rename icon toggles editing closed instead of reopening it.
        inline_edit_dev_on_down_ = inline_edit_.ActiveDeviceId();
    }

    pressed_item_ = *hit;
    has_pressed_  = true;

    if (hit->kind == HitKind::ScrollbarTrack) {
        if (inline_edit_.IsActive()) inline_edit_.Commit();
        scrollbar_drag_ = true;
        ::SetCapture(hwnd_);
        OnPointerMove(x_dip, y_dip, 0);
        return;
    }

    if (hit->kind == HitKind::SettingOpacitySlider) {
        if (inline_edit_.IsActive()) inline_edit_.Commit();
        dragging_opacity_  = true;
        opacity_slider_rc_ = hit->rect;
        ::SetCapture(hwnd_);
        DispatchOpacityDrag(x_dip);
        return;
    }
    InvalidateRender();
}

void MiniSettingsPanel::OnLButtonUp(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    if (dragging_opacity_) {
        dragging_opacity_ = false;
        has_pressed_      = false;
        if (::GetCapture() == hwnd_) ::ReleaseCapture();
        InvalidateRender();
        return;
    }
    if (scrollbar_drag_) {
        scrollbar_drag_ = false;
        has_pressed_    = false;
        if (::GetCapture() == hwnd_) ::ReleaseCapture();
        return;
    }

    const bool had_press = has_pressed_;
    const HitItem prev_press = pressed_item_;
    has_pressed_ = false;

    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (!had_press || !hit || !hit->SameTarget(prev_press)) {
        InvalidateRender();
        return;
    }

    if (hit->kind != HitKind::SettingHotkeyRecord && recording_hotkey_) {
        SetRecordingHotkey(false);
        InvalidateRender();
    }

    switch (hit->kind) {
    case HitKind::HeaderClose:
        if (cb_.on_close_requested) cb_.on_close_requested(cb_ctx_);
        break;
    case HitKind::DeviceSetDefault:
        if (hit->id < row_device_ids_.size() && cb_.on_set_default_device) {
            cb_.on_set_default_device(cb_ctx_, row_device_ids_[hit->id].c_str(), sr::audio::DataFlow::Render, true);
        }
        break;
    case HitKind::DeviceToggleHide:
        if (hit->id < row_device_ids_.size() && cb_.on_toggle_device_hidden) {
            cb_.on_toggle_device_hidden(cb_ctx_, row_device_ids_[hit->id].c_str());
        }
        break;
    case HitKind::DeviceRename:
        if (hit->id < row_device_ids_.size() && hit->id < row_edit_rects_.size() && snap_) {
            const std::wstring& dev_id = row_device_ids_[hit->id];
            const bool was_toggling_same = !inline_edit_dev_on_down_.empty() && WideEqCI(inline_edit_dev_on_down_, dev_id);
            inline_edit_dev_on_down_.clear();
            if (was_toggling_same || (inline_edit_.IsActive() && WideEqCI(inline_edit_.ActiveDeviceId(), dev_id))) {
                if (inline_edit_.IsActive()) {
                    inline_edit_.Commit();
                }
                InvalidateRender();
                break;
            }
            std::wstring init_txt = FindAlias(cfg_, dev_id);
            if (init_txt.empty()) {
                for (const auto& ep : snap_->render_endpoints) {
                    if (WideEqCI(ep.id, dev_id)) { init_txt = ep.friendly_name; break; }
                }
            }
            const RectF er = row_edit_rects_[hit->id];
            const float top_dip = std::clamp(er.y, viewport_rc_.y, std::max(viewport_rc_.y, viewport_rc_.Bottom() - 26.0f));
            const float bot_dip = std::min(viewport_rc_.Bottom(), top_dip + std::max(26.0f, er.h));
            POINT tl{ DipToPx(er.x), DipToPx(top_dip) };
            POINT br{ DipToPx(er.Right()), DipToPx(bot_dip) };
            ::ClientToScreen(hwnd_, &tl);
            ::ClientToScreen(hwnd_, &br);
            const RECT screen_rc{ tl.x, tl.y, br.x, br.y };
            if (inline_edit_.Begin(hwnd_, tray_host_hwnd_, dismiss_msg_, hinst_, screen_rc, dpi_, pal_, dev_id, init_txt, &OnInlineEditDoneThunk, this)) {
                InvalidateRender();
            }
        }
        break;
    case HitKind::DeviceClearAlias:
        if (hit->id < row_device_ids_.size() && cb_.on_set_device_alias) {
            cb_.on_set_device_alias(cb_ctx_, row_device_ids_[hit->id].c_str(), L"");
        }
        break;
    case HitKind::ToggleDevicesSection:
        if (inline_edit_.IsActive()) inline_edit_.Commit();
        devices_expanded_ = !devices_expanded_;
        InvalidateRender();
        break;
    case HitKind::ShowAllHidden:
        if (cb_.on_show_all_hidden) cb_.on_show_all_hidden(cb_ctx_);
        break;
    case HitKind::SettingChoice:
        if (cb_.on_setting_choice) cb_.on_setting_choice(cb_ctx_, static_cast<SettingChoiceId>(hit->id), hit->sub_id);
        break;
    case HitKind::SettingToggle:
        if (cb_.on_setting_toggle) cb_.on_setting_toggle(cb_ctx_, static_cast<SettingToggleId>(hit->id));
        break;
    case HitKind::SettingHotkeyRecord:
        SetRecordingHotkey(!recording_hotkey_);
        if (recording_hotkey_) ::SetFocus(hwnd_);
        InvalidateRender();
        break;
    case HitKind::SettingHotkeyDefault:
        SetRecordingHotkey(false);
        if (cb_.on_setting_hotkey) cb_.on_setting_hotkey(cb_ctx_, kDefaultHotkeyMods, kDefaultHotkeyVk);
        InvalidateRender();
        break;
    case HitKind::SettingHotkeyClear:
        SetRecordingHotkey(false);
        if (cb_.on_setting_hotkey) cb_.on_setting_hotkey(cb_ctx_, 0, 0);
        InvalidateRender();
        break;
    case HitKind::SettingAdjustPos:
        if (cb_.on_trigger_adjust_pos) cb_.on_trigger_adjust_pos(cb_ctx_);
        break;
    case HitKind::SettingResetPos:
        if (cb_.on_reset_panel_pos) cb_.on_reset_panel_pos(cb_ctx_);
        break;
    case HitKind::SettingOpenDataDir:
        if (cb_.on_open_data_folder) cb_.on_open_data_folder(cb_ctx_);
        break;
    case HitKind::SettingResetAllRoutes:
        if (cb_.on_reset_all_routes) cb_.on_reset_all_routes(cb_ctx_);
        break;
    case HitKind::SettingExit:
        if (cb_.on_exit_app) cb_.on_exit_app(cb_ctx_);
        break;
    default:
        break;
    }
}

void MiniSettingsPanel::OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM /*keys*/) noexcept {
    if (cb_.on_setting_opacity) {
        const HitItem* hit = hits_.HitTest(x_dip, y_dip);
        if (hit && hit->kind == HitKind::SettingOpacitySlider) {
            const int step = (delta > 0) ? 5 : -5;
            const int next = std::clamp(cfg_.background_opacity + step, 0, 100);
            optimistic_opacity_     = next;
            cfg_.background_opacity = next;
            cb_.on_setting_opacity(cb_ctx_, next);
            InvalidateRender();
            return;
        }
    }

    if (inline_edit_.IsActive()) {
        inline_edit_.Commit();
    }

    const float max_s = std::max(0.0f, content_h_ - viewport_rc_.h);
    if (max_s <= 0.0f) return;
    scroll_y_ = std::clamp(scroll_y_ - (static_cast<float>(delta) / 120.0f) * 48.0f, 0.0f, max_s);
    InvalidateRender();
}

void MiniSettingsPanel::HandleHotkeyCapture(WPARAM vk) noexcept {
    if (!recording_hotkey_) return;
    if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
        vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
        vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
        vk == VK_LWIN    || vk == VK_RWIN) {
        return;
    }

    uint32_t mods = 0;
    if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= MOD_CONTROL;
    if ((::GetKeyState(VK_MENU)    & 0x8000) != 0) mods |= MOD_ALT;
    if ((::GetKeyState(VK_SHIFT)   & 0x8000) != 0) mods |= MOD_SHIFT;
    if ((::GetKeyState(VK_LWIN)    & 0x8000) != 0 || (::GetKeyState(VK_RWIN) & 0x8000) != 0) mods |= MOD_WIN;

    if (mods == 0u && !(vk >= VK_F1 && vk <= VK_F24)) {
        return;
    }

    // Reject dangerous/OS-reserved system shortcuts (Alt+F4, Ctrl+Alt+Del, Win+L).
    if ((mods == MOD_ALT && vk == VK_F4) ||
        (mods == (MOD_CONTROL | MOD_ALT) && vk == VK_DELETE) ||
        (mods == MOD_WIN && vk == 'L')) {
        if ((mods & MOD_ALT) != 0u) {
            swallow_next_syschar_ = true;
        }
        return;
    }

    const bool alt_held = (mods & MOD_ALT) != 0u;
    SetRecordingHotkey(false);
    swallow_next_syschar_ = alt_held;
    if (cb_.on_setting_hotkey) {
        cb_.on_setting_hotkey(cb_ctx_, mods, static_cast<uint32_t>(vk));
    }
    InvalidateRender();
}

void MiniSettingsPanel::OnKeyDown(WPARAM vk, LPARAM /*lparam*/) noexcept {
    if (recording_hotkey_) HandleHotkeyCapture(vk);
}

void MiniSettingsPanel::OnSysKeyDown(WPARAM vk, LPARAM /*lparam*/) noexcept {
    if (recording_hotkey_) HandleHotkeyCapture(vk);
}

void MiniSettingsPanel::OnSysChar(WPARAM /*ch*/, LPARAM /*lparam*/, bool& handled) noexcept {
    if (recording_hotkey_ || swallow_next_syschar_) {
        swallow_next_syschar_ = false;
        handled = true;
    }
}

void MiniSettingsPanel::OnEscapePressed() noexcept {
    if (recording_hotkey_) {
        SetRecordingHotkey(false);
        InvalidateRender();
        return;
    }
    if (inline_edit_.IsActive()) {
        inline_edit_.Cancel();
        return;
    }
    if (cb_.on_close_requested) cb_.on_close_requested(cb_ctx_);
}

void MiniSettingsPanel::OnDeviceLostDetected() noexcept {
    if (cb_.on_device_lost) cb_.on_device_lost(cb_ctx_);
}

HCURSOR MiniSettingsPanel::ResolveCursor(float x_dip, float y_dip) const noexcept {
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (hit && hit->kind != HitKind::None && hit->kind != HitKind::ScrollbarTrack) {
        return ::LoadCursorW(nullptr, IDC_HAND);
    }
    return ::LoadCursorW(nullptr, IDC_ARROW);
}

void MiniSettingsPanel::OnInlineEditDoneThunk(
    void*               ctx,
    const std::wstring& dev_id,
    const std::wstring& text,
    bool                committed) {
    auto* self = static_cast<MiniSettingsPanel*>(ctx);
    if (self == nullptr) return;
    if (committed && self->cb_.on_set_device_alias) {
        size_t first = 0;
        while (first < text.size() && (text[first] == L' ' || text[first] == L'\t')) ++first;
        size_t last = text.size();
        while (last > first && (text[last - 1] == L' ' || text[last - 1] == L'\t')) --last;
        std::wstring trimmed = text.substr(first, last - first);

        if (!trimmed.empty() && self->snap_) {
            for (const auto& ep : self->snap_->render_endpoints) {
                if (WideEqCI(ep.id, dev_id) && trimmed == ep.friendly_name) {
                    trimmed.clear();
                    break;
                }
            }
        }
        self->cb_.on_set_device_alias(self->cb_ctx_, dev_id.c_str(), trimmed.c_str());
    }
    self->InvalidateRender();
}

} // namespace sr::ui
