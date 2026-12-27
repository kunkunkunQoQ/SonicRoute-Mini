#include "views/quick_panel.hpp"
#include "views/device_targets.hpp"

#include "sr_platform/i18n.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#ifndef SR_MINI_VERSION_STRING
#define SR_MINI_VERSION_STRING "1.01"
#endif

namespace sr::ui {

namespace {

constexpr wchar_t   kQuickPanelClass[]   = L"SonicRouteMini_QuickPanel";
constexpr float     kPadX                = 17.0f;
constexpr float     kPadTop              = 15.0f;
constexpr float     kPadBottom           = 13.0f;
constexpr float     kFooterH             = 28.0f;
constexpr float     kResizeGripDip       = 5.0f;
constexpr float     kExpandedDeviceInset = 10.0f;
constexpr float     kExpandDurationMs    = 180.0f;
constexpr float     kCollapseDurationMs  = 140.0f;
constexpr ULONGLONG kDragGuardTimeoutMs  = 450ULL;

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

bool IsEndpointHidden(const sr::platform::MiniConfig& cfg, std::wstring_view id) noexcept {
    for (const auto& h : cfg.hidden_device_ids) {
        if (WideEqCI(h, id)) return true;
    }
    return false;
}

std::wstring EndpointDisplayName(const sr::platform::MiniConfig& cfg, const sr::audio::EndpointInfo& ep) {
    for (const auto& al : cfg.device_aliases) {
        if (WideEqCI(al.id, ep.id) && !al.alias.empty()) {
            return al.alias;
        }
    }
    return ep.friendly_name;
}

std::wstring ResolveRouteShortName(
    const sr::platform::MiniConfig&          cfg,
    const std::vector<sr::audio::EndpointInfo>& eps,
    std::wstring_view                        routed_id) {
    if (routed_id.empty()) {
        return {};
    }
    for (const auto& ep : eps) {
        if (WideEqCI(ep.id, routed_id)) {
            return ShortDeviceName(EndpointDisplayName(cfg, ep));
        }
    }
    return {};
}

float QueryMonitorDpiForPoint(POINT pt) noexcept {
    HMONITOR mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (mon != nullptr) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        HMODULE shcore = ::GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (shcore != nullptr) {
            auto fn = reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(shcore, "GetDpiForMonitor"));
            if (fn != nullptr) {
                UINT dx = 96, dy = 96;
                if (SUCCEEDED(fn(mon, 0, &dx, &dy)) && dx > 0) {
                    return static_cast<float>(dx);
                }
            }
        }
    }
    const UINT sys_dpi = ::GetDpiForSystem();
    return (sys_dpi > 0u) ? static_cast<float>(sys_dpi) : 96.0f;
}

float MeasureDevicePillWidth(GpuContext& gpu, std::wstring_view label, float max_w) noexcept {
    const float text_w = MeasureTextWidthDip(gpu, label, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    return std::clamp(std::ceil(text_w + 18.0f), 48.0f, max_w);
}

float PrimaryMonitorDpiScale() noexcept {
    return QueryMonitorDpiForPoint(POINT{ 0, 0 }) / 96.0f;
}

bool AppHasMirrorSink(const sr::audio::AppAudioInfo& app, std::wstring_view ep_id) noexcept {
    for (const auto& s : app.mirror_sink_ids) {
        if (WideEqCI(s, ep_id)) return true;
    }
    return false;
}

bool IsFocusableHit(HitKind k) noexcept {
    return k != HitKind::None && k != HitKind::ResizeGripTop && k != HitKind::ResizeGripBottom &&
           k != HitKind::ScrollbarTrack && k != HitKind::ClearToast;
}

} // namespace

RECT ComputeTaskbarAnchoredRect(
    POINT  /*tray_hint_pt*/,
    bool   /*has_tray_rect*/,
    RECT   /*tray_icon_rect*/,
    float  width_dip,
    float  height_dip,
    int    pos_mode,
    int    custom_x_dip,
    int    custom_y_dip,
    float* out_dpi) noexcept {
    // Verbatim QuickPanelWindow.Backgrounds.cs::GetConfiguredPlacement:
    // Default anchors cleanly to the right edge of the primary monitor work area;
    // Custom uses primary-monitor DIP coordinates clamped strictly into the target monitor's work area.
    int px = 0;
    int py = 0;
    // Allow negative virtual-screen coordinates for monitors left of / above primary.
    // Treat legacy (-1, -1) with pos_mode == 1 as unset so reset configs behave cleanly.
    const bool is_custom = (pos_mode == 1 && !(custom_x_dip == -1 && custom_y_dip == -1));
    if (is_custom) {
        const float primary_scale = PrimaryMonitorDpiScale();
        px = static_cast<int>(std::lround(static_cast<float>(custom_x_dip) * primary_scale));
        py = static_cast<int>(std::lround(static_cast<float>(custom_y_dip) * primary_scale));
    }

    const POINT probe{ px, py };
    HMONITOR mon = ::MonitorFromPoint(probe, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{ 0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN) };
    if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
        work = mi.rcWork;
    }

    const float dpi   = QueryMonitorDpiForPoint(probe);
    const float scale = dpi / 96.0f;
    if (out_dpi != nullptr) {
        *out_dpi = dpi;
    }

    float h_dip = std::clamp(height_dip, QuickPanel::kMinHeightDip, QuickPanel::kMaxHeightDip);
    h_dip = std::min(h_dip, std::max(240.0f, static_cast<float>(work.bottom - work.top) / scale - 16.0f));

    const int w_px = std::max(240, static_cast<int>(std::lround(width_dip * scale)));
    const int h_px = std::max(240, static_cast<int>(std::lround(h_dip * scale)));

    if (!is_custom) {
        px = static_cast<int>(work.right) - w_px - static_cast<int>(std::lround(12.0f * scale));
        py = std::max(
            static_cast<int>(work.top) + static_cast<int>(std::lround(6.0f * scale)),
            static_cast<int>(work.bottom) - h_px - static_cast<int>(std::lround(10.0f * scale)));
    }

    const int max_x = std::max(static_cast<int>(work.left), static_cast<int>(work.right) - w_px);
    const int max_y = std::max(static_cast<int>(work.top), static_cast<int>(work.bottom) - h_px);
    px = std::clamp(px, static_cast<int>(work.left), max_x);
    py = std::clamp(py, static_cast<int>(work.top), max_y);

    return RECT{ px, py, px + w_px, py + h_px };
}

void QuickPanel::Bind(
    sr::audio::AudioEngine*    engine,
    const QuickPanelCallbacks& cb,
    void*                      cb_ctx) noexcept {
    engine_ = engine;
    cb_     = cb;
    cb_ctx_ = cb_ctx;
}

void QuickPanel::SyncState(
    sr::audio::SnapshotPtr          snap,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal,
    IconAtlas*                      icons,
    bool                            device_panel_open,
    bool                            settings_panel_open,
    bool                            combo_popup_open) noexcept {
    if (RenderTargetsChanged(snap_.Get(), snap.Get()) || cfg_.hidden_device_ids != cfg.hidden_device_ids) {
        hits_.Clear();
        has_pressed_ = false;
        show_focus_ = false;
        if (drag_.dragging && drag_.is_master && (!snap || !WideEqCI(drag_.endpoint_id, snap->default_render_id))) {
            OnLButtonUp(0, 0, 0);
        }
    }
    snap_                = std::move(snap);
    cfg_                 = cfg;
    pal_                 = pal;
    icons_               = icons;
    device_panel_open_   = device_panel_open;
    settings_panel_open_ = settings_panel_open;
    combo_popup_open_    = combo_popup_open;

    // Prune smooth_peaks_ for exited PIDs and clear expanded_pid_ if the app exited.
    if (!snap_) {
        smooth_peaks_.clear();
        expanded_pid_   = 0;
        collapsing_pid_ = 0;
        expand_animating_ = false;
    } else {
        auto has_pid = [&](uint32_t pid) noexcept -> bool {
            for (const auto& app : snap_->apps) {
                if (app.pid == pid) return true;
            }
            return false;
        };
        if (expanded_pid_ != 0u && !has_pid(expanded_pid_)) {
            expanded_pid_ = 0u;
        }
        if (collapsing_pid_ != 0u && !has_pid(collapsing_pid_)) {
            collapsing_pid_ = 0u;
        }
        if (!smooth_peaks_.empty()) {
            smooth_peaks_.erase(
                std::remove_if(smooth_peaks_.begin(), smooth_peaks_.end(), [&](const SmoothPeakEntry& e) {
                    if (e.key == 0u) return false; // key 0 = master endpoint peak
                    return !has_pid(e.key);
                }),
                smooth_peaks_.end());
        }
    }

    InvalidateRender();
}

void QuickPanel::ShowAnchored(
    HINSTANCE                       hinst,
    HWND                            tray_host_hwnd,
    UINT                            dismiss_msg,
    GpuContext&                     gpu,
    IconAtlas*                      icons,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal,
    POINT                           tray_hint_pt,
    bool                            has_tray_rect,
    RECT                            tray_icon_rect,
    bool                            device_panel_open,
    bool                            settings_panel_open,
    bool                            activate) noexcept {
    cfg_                 = cfg;
    pal_                 = pal;
    icons_               = icons;
    device_panel_open_   = device_panel_open;
    settings_panel_open_ = settings_panel_open;
    show_focus_          = false;

    const auto backdrop_pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
    if (!EnsureCreated(hinst, tray_host_hwnd, dismiss_msg, kQuickPanelClass, gpu, pal.dark, backdrop_pref, pal.high_contrast, cfg.background_opacity)) {
        return;
    }

    const float h_dip = std::clamp(static_cast<float>(cfg.panel_height_dip), kMinHeightDip, kMaxHeightDip);
    float mon_dpi = 96.0f;
    const RECT rc = ComputeTaskbarAnchoredRect(
        tray_hint_pt,
        has_tray_rect,
        tray_icon_rect,
        kPanelWidthDip,
        h_dip,
        cfg.pos_mode,
        cfg.custom_x_dip,
        cfg.custom_y_dip,
        &mon_dpi);
    dpi_            = mon_dpi;
    last_frame_qpc_ = QueryQpcNow();

    pal_ = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, backdrop_.backdrop_active, cfg.background_opacity, backdrop_.provides_window_fill);
    ShowAnimated(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, 0.0f, 16.0f, 190.0f, activate);
}

void QuickPanel::BeginRepositionMode() noexcept {
    CancelEntranceAnimation();
    reposition_mode_ = true;
    if (hwnd_ != nullptr) {
        ::GetWindowRect(hwnd_, &reposition_orig_rc_);
    }
    InvalidateRender();
}

void QuickPanel::CancelRepositionMode() noexcept {
    if (!reposition_mode_) return;
    reposition_mode_ = false;
    win_drag_        = WindowDragKind::None;
    if (::GetCapture() == hwnd_) ::ReleaseCapture();
    if (hwnd_ != nullptr && reposition_orig_rc_.right > reposition_orig_rc_.left) {
        MoveResize(
            reposition_orig_rc_.left,
            reposition_orig_rc_.top,
            reposition_orig_rc_.right - reposition_orig_rc_.left,
            reposition_orig_rc_.bottom - reposition_orig_rc_.top);
        if (cb_.on_geometry_changed) cb_.on_geometry_changed(cb_ctx_);
    }
    InvalidateRender();
}

void QuickPanel::RepositionToConfigured(const sr::platform::MiniConfig& cfg) noexcept {
    cfg_             = cfg;
    reposition_mode_ = false;
    win_drag_        = WindowDragKind::None;
    if (hwnd_ == nullptr) return;
    float mon_dpi = dpi_;
    const float h_dip = std::clamp(static_cast<float>(cfg.panel_height_dip), kMinHeightDip, kMaxHeightDip);
    const RECT rc = ComputeTaskbarAnchoredRect(
        POINT{ 0, 0 }, false, RECT{}, kPanelWidthDip, h_dip,
        cfg.pos_mode, cfg.custom_x_dip, cfg.custom_y_dip, &mon_dpi);
    dpi_ = mon_dpi;
    MoveResize(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
    if (cb_.on_geometry_changed) cb_.on_geometry_changed(cb_ctx_);
    InvalidateRender();
}

void QuickPanel::SetToast(std::wstring text, bool is_error) noexcept {
    toast_text_     = std::move(text);
    toast_is_error_ = is_error;
    InvalidateRender();
}

void QuickPanel::ClearToast() noexcept {
    if (!toast_text_.empty()) {
        toast_text_.clear();
        toast_is_error_ = false;
        InvalidateRender();
    }
}

void QuickPanel::ApplyOptimisticEndpoints(
    const std::vector<sr::platform::LinkedWriteAction>& actions,
    uint32_t                                            drag_ver) noexcept {
    if (!snap_) return;
    std::wstring def_id = snap_->default_render_id;
    if (def_id.empty() && !snap_->render_endpoints.empty()) {
        def_id = snap_->render_endpoints[0].id;
    }
    if (def_id.empty()) return;

    const ULONGLONG expire = ::GetTickCount64() + kDragGuardTimeoutMs;
    for (const auto& act : actions) {
        if (!WideEqCI(act.id, def_id)) continue;
        if (!WideEqCI(opt_master_.endpoint_id, def_id)) {
            opt_master_.endpoint_id = def_id;
            opt_master_.scalar      = -1.0f;
            opt_master_.muted       = -1;
        }
        if (act.target_pct >= 0) {
            opt_master_.scalar = static_cast<float>(std::clamp(act.target_pct, 0, 100)) * 0.01f;
        }
        if (act.mute_op == sr::platform::LinkedMuteOp::Mute) {
            opt_master_.muted = 1;
        } else if (act.mute_op == sr::platform::LinkedMuteOp::Unmute) {
            opt_master_.muted = 0;
        }
        opt_master_.drag_version     = drag_ver;
        opt_master_.guard_until_tick = expire;
        InvalidateRender();
        break;
    }
}

void QuickPanel::NotifyCommandCompleted(const sr::audio::CommandResult& res) noexcept {
    if (drag_.holding_guard && !drag_.dragging && !drag_.is_master && res.drag_version >= drag_.drag_version) {
        drag_.holding_guard = false;
        InvalidateRender();
    }
}

void QuickPanel::RetireCompletedOptimistic(uint32_t completed_ver) noexcept {
    if (drag_.dragging) {
        return;
    }
    const ULONGLONG now = ::GetTickCount64();
    bool changed = false;
    if (drag_.holding_guard && drag_.is_master && (opt_master_.drag_version <= completed_ver || now >= drag_.guard_until_tick)) {
        drag_.holding_guard = false;
        changed = true;
    }
    if (!opt_master_.endpoint_id.empty() && (opt_master_.drag_version <= completed_ver || now >= opt_master_.guard_until_tick)) {
        opt_master_.endpoint_id.clear();
        opt_master_.scalar = -1.0f;
        opt_master_.muted  = -1;
        changed = true;
    }
    if (changed) {
        InvalidateRender();
    }
}

bool QuickPanel::NeedsAnimation() const noexcept {
    if (!visible_) return false;
    if (PanelWindowBase::NeedsAnimation()) return true;
    if (expand_animating_) return true;
    if (cfg_.show_peak_meter) {
        if (any_peak_nonzero_) return true;
        if (engine_ && engine_->HasActivePeakSignal()) return true;
    }
    return false;
}

float QuickPanel::ReadAndSmoothPeak(uint32_t key, uint32_t peak_slot, float dt_sec) noexcept {
    float raw = 0.0f;
    if (cfg_.show_peak_meter && engine_ && snap_ && peak_slot < sr::audio::kMaxPeakSlots) {
        raw = engine_->ReadPeak(snap_->generation, peak_slot);
    }

    for (auto& e : smooth_peaks_) {
        if (e.key == key) {
            e.level = StepPeakSmooth(e.level, raw, dt_sec);
            if (e.level > 0.005f) any_peak_nonzero_ = true;
            return e.level;
        }
    }

    const float next = StepPeakSmooth(0.0f, raw, dt_sec);
    if (smooth_peaks_.size() < 64) {
        smooth_peaks_.push_back(SmoothPeakEntry{ key, next });
    }
    if (next > 0.005f) any_peak_nonzero_ = true;
    return next;
}

float QuickPanel::EffectiveMasterVolume(const sr::audio::EndpointInfo& ep) const noexcept {
    const ULONGLONG now = ::GetTickCount64();
    if ((drag_.dragging || (drag_.holding_guard && now < drag_.guard_until_tick)) &&
        drag_.is_master && WideEqCI(drag_.endpoint_id, ep.id)) {
        return drag_.optimistic_val;
    }
    if (opt_master_.scalar >= 0.0f && now < opt_master_.guard_until_tick &&
        WideEqCI(opt_master_.endpoint_id, ep.id)) {
        return opt_master_.scalar;
    }
    return ep.volume_scalar;
}

bool QuickPanel::EffectiveMasterMuted(const sr::audio::EndpointInfo& ep) const noexcept {
    const ULONGLONG now = ::GetTickCount64();
    if (opt_master_.muted >= 0 && now < opt_master_.guard_until_tick &&
        WideEqCI(opt_master_.endpoint_id, ep.id)) {
        return opt_master_.muted != 0;
    }
    return ep.muted;
}

float QuickPanel::EffectiveAppVolume(const sr::audio::AppAudioInfo& app) const noexcept {
    const ULONGLONG now = ::GetTickCount64();
    if ((drag_.dragging || (drag_.holding_guard && now < drag_.guard_until_tick)) &&
        !drag_.is_master && drag_.pid == app.pid) {
        return drag_.optimistic_val;
    }
    return app.render_volume;
}

float QuickPanel::ComputeExpandedDrawerHeight(
    GpuContext&                                        gpu,
    const std::vector<const sr::audio::EndpointInfo*>& outputs,
    float                                              avail_w) const noexcept {
    constexpr float btn_h = 26.0f;
    constexpr float gap_x = 5.0f;
    constexpr float gap_y = 5.0f;
    float cx = 0.0f;
    float cy = 0.0f;
    const std::wstring def_lbl = ShortDeviceName(sr::platform::Tr(sr::platform::StrId::FollowSystemDefault));
    const float def_w = MeasureDevicePillWidth(gpu, def_lbl, avail_w);
    cx = def_w + gap_x;
    for (const auto* ep : outputs) {
        const std::wstring lbl = ShortDeviceName(EndpointDisplayName(cfg_, *ep));
        const float bw = MeasureDevicePillWidth(gpu, lbl, avail_w);
        if (cx > 0.0f && cx + bw > avail_w) {
            cx = 0.0f;
            cy += btn_h + gap_y;
        }
        cx += bw + gap_x;
    }
    return 4.0f + 20.0f + cy + btn_h + 6.0f;
}

void QuickPanel::OnRender(PanelSurface& surf, GpuContext& gpu) noexcept {
    using sr::platform::StrId;
    using sr::platform::Tr;

    hits_.Clear();
    hits_.Reserve(112);

    const float dt_sec = StepFrameDeltaSec(last_frame_qpc_);
    any_peak_nonzero_  = false;

    if (expand_animating_) {
        const double elapsed_ms = static_cast<double>(QueryQpcNow() - expand_start_qpc_) / QueryQpcFreqMs();
        const float raw_t = static_cast<float>(elapsed_ms / std::max(1.0, static_cast<double>(expand_duration_ms_)));
        if (raw_t >= 1.0f) {
            expand_progress_  = 1.0f;
            expand_animating_ = false;
            collapsing_pid_   = 0;
        } else {
            expand_progress_ = EaseOutCubic(std::clamp(raw_t, 0.0f, 1.0f));
        }
    }

    const float w      = WidthDip();
    const float h      = HeightDip();
    const float radius = backdrop_.rounded_by_dwm ? 0.0f : 12.0f;

    // Exact QuickPanelWindow outer surface (r=12, 1px Border, or 2px Accent border when in Adjust Position mode!)
    DrawRoundedSurface(
        surf,
        RectF{ 0.0f, 0.0f, w, h },
        radius,
        pal_.window_bg,
        reposition_mode_ ? pal_.accent : pal_.border,
        reposition_mode_ ? 2.0f : 1.0f);

    // Top & bottom 5 DIP invisible resize grips
    hits_.Add(RectF{ 12.0f, 0.0f, w - 24.0f, kResizeGripDip }, HitKind::ResizeGripTop);
    hits_.Add(RectF{ 12.0f, h - kResizeGripDip, w - 24.0f, kResizeGripDip }, HitKind::ResizeGripBottom);

    const float inner_w = w - kPadX * 2.0f;
    float y = kPadTop;

    auto is_hov = [&](HitKind k, uint32_t id = 0, int32_t sub = 0) noexcept -> bool {
        return has_hover_ && hover_item_.kind == k && hover_item_.id == id && hover_item_.sub_id == sub;
    };
    auto is_prs = [&](HitKind k, uint32_t id = 0, int32_t sub = 0) noexcept -> bool {
        return has_pressed_ && pressed_item_.kind == k && pressed_item_.id == id && pressed_item_.sub_id == sub;
    };
    auto is_foc = [&](HitKind k, uint32_t id = 0, int32_t sub = 0) noexcept -> bool {
        return show_focus_ && focus_item_.kind == k && focus_item_.id == id && focus_item_.sub_id == sub;
    };

    // ==================== 1. Header Bar (Verbatim QuickPanelWindow.cs L830-862) ====================
    {
        const RectF header_rc{ kPadX, y, inner_w, 32.0f };
        const std::wstring_view title_str = Tr(StrId::PanelTitle);
        const float title_w = std::min(inner_w * 0.62f, std::ceil(MeasureTextWidthDip(gpu, title_str, 14.0f, DWRITE_FONT_WEIGHT_BOLD)) + 12.0f);
        const RectF title_rc{ kPadX, y, title_w, 28.0f };
        hits_.Add(title_rc, HitKind::TitlePin);

        const bool thov = is_hov(HitKind::TitlePin);
        const bool tprs = is_prs(HitKind::TitlePin);
        if (tprs) {
            DrawRoundedSurface(surf, title_rc, 4.0f, pal_.nav_selected);
        } else if (thov) {
            DrawRoundedSurface(surf, title_rc, 4.0f, pal_.nav_hover);
        }

        DrawTextEllipsis(
            surf,
            gpu,
            RectF{ title_rc.x + 2.0f, title_rc.y, title_rc.w - 4.0f, title_rc.h },
            title_str,
            (pinned_ || reposition_mode_) ? pal_.accent : pal_.text_primary,
            14.0f,
            DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

        if (is_foc(HitKind::TitlePin)) DrawFocusRing(surf, pal_, title_rc, 4.0f);

        // Right-aligned status / error / version text (10.5 DIP)
        const RectF status_rc{ title_rc.Right() + 4.0f, y, std::max(0.0f, header_rc.Right() - title_rc.Right() - 4.0f), 28.0f };
        if (!toast_text_.empty()) {
            hits_.Add(status_rc, HitKind::ClearToast);
            DrawTextEllipsis(
                surf,
                gpu,
                status_rc,
                toast_text_,
                toast_is_error_ ? pal_.danger : pal_.text_primary,
                10.5f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else if (reposition_mode_) {
            DrawTextEllipsis(
                surf,
                gpu,
                status_rc,
                Tr(StrId::PosCustom),
                pal_.accent,
                10.5f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_TEXT_ALIGNMENT_TRAILING);
        } else {
            std::wstring ver = L"v" + sr::platform::Utf8ToWide(SR_MINI_VERSION_STRING);
            DrawTextEllipsis(
                surf,
                gpu,
                status_rc,
                ver,
                pal_.text_secondary,
                10.5f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_TRAILING);
        }

        y = header_rc.Bottom() + 10.0f;
    }

    // Collect visible render endpoints
    std::vector<const sr::audio::EndpointInfo*> visible_outputs;
    const sr::audio::EndpointInfo* default_output = nullptr;

    if (snap_) {
        visible_outputs.reserve(snap_->render_endpoints.size());
        for (const auto& ep : snap_->render_endpoints) {
            if (!ep.available) continue;
            if (WideEqCI(ep.id, snap_->default_render_id)) {
                default_output = &ep;
            }
            if (!IsEndpointHidden(cfg_, ep.id)) {
                visible_outputs.push_back(&ep);
            }
        }
        if (visible_outputs.empty()) {
            for (const auto& ep : snap_->render_endpoints) {
                if (ep.available) visible_outputs.push_back(&ep);
            }
        }
        if (!default_output && !visible_outputs.empty()) {
            default_output = visible_outputs[0];
        }
    }

    // ==================== 2. Master Output Combo + Extra Panel Toggle (Verbatim L864-891) ====================
    {
        constexpr float exp_btn_sz = 32.0f;
        const RectF extra_rc{ kPadX + inner_w - exp_btn_sz, y, exp_btn_sz, exp_btn_sz };
        const RectF combo_rc{ kPadX, y, std::max(60.0f, extra_rc.x - 6.0f - kPadX), 32.0f };
        hits_.Add(combo_rc, HitKind::MasterCombo);
        hits_.Add(extra_rc, HitKind::ToggleExtra);

        // Right 32x32 Device Volumes panel toggle (ChevronUp rotated 180° when open!)
        const bool ehov = is_hov(HitKind::ToggleExtra);
        const bool eprs = is_prs(HitKind::ToggleExtra);
        const UiColor ebg = device_panel_open_ ? pal_.nav_selected : (eprs ? pal_.nav_selected : (ehov ? pal_.nav_hover : pal_.surface_bg_alpha));
        const UiColor ebd = (device_panel_open_ || ehov || eprs || is_foc(HitKind::ToggleExtra)) ? pal_.accent : pal_.border;
        DrawRoundedSurface(surf, extra_rc, 8.0f, ebg, ebd, 1.0f);
        DrawVectorIcon(
            surf,
            gpu,
            RectF{ extra_rc.CenterX() - 5.0f, extra_rc.CenterY() - 5.0f, 10.0f, 10.0f },
            IconGlyph::ChevronUp,
            device_panel_open_ ? (pal_.dark ? pal_.text_primary : pal_.accent) : pal_.text_secondary,
            1.8f,
            device_panel_open_ ? 180.0f : 0.0f);

        // Left Master Output Combo (Headphones 14x14 + Name 12.5 + ChevronDown 11x11)
        const bool chov = is_hov(HitKind::MasterCombo);
        const UiColor cbd = (combo_popup_open_ || chov || is_foc(HitKind::MasterCombo)) ? pal_.accent : pal_.border;
        DrawRoundedSurface(surf, combo_rc, 8.0f, pal_.surface_bg_alpha, cbd, 1.0f);
        DrawVectorIcon(
            surf,
            gpu,
            RectF{ combo_rc.x + 10.0f, combo_rc.CenterY() - 7.0f, 14.0f, 14.0f },
            IconGlyph::Headphones,
            pal_.text_primary,
            1.7f);
        const std::wstring def_name = default_output
            ? EndpointDisplayName(cfg_, *default_output)
            : std::wstring(Tr(StrId::NoDevicesAvailable));
        DrawTextEllipsis(
            surf,
            gpu,
            RectF{ combo_rc.x + 30.0f, combo_rc.y, std::max(20.0f, combo_rc.w - 52.0f), combo_rc.h },
            def_name,
            pal_.text_primary,
            12.5f);
        DrawVectorIcon(
            surf,
            gpu,
            RectF{ combo_rc.Right() - 20.0f, combo_rc.CenterY() - 5.5f, 11.0f, 11.0f },
            IconGlyph::ChevronDown,
            pal_.text_secondary,
            1.8f,
            combo_popup_open_ ? 180.0f : 0.0f);

        y = combo_rc.Bottom() + 10.0f;
    }

    // ==================== 3. Master Volume Row (Verbatim L893-913) ====================
    {
        const RectF mute_rc{ kPadX + 4.0f, y + 1.0f, 30.0f, 30.0f };
        const RectF pct_rc{ kPadX + inner_w - 42.0f, y, 42.0f, 32.0f };
        const RectF slider_rc{ mute_rc.Right() + 2.0f, y, std::max(40.0f, pct_rc.x - 6.0f - (mute_rc.Right() + 2.0f)), 32.0f };

        const float master_vol   = default_output ? EffectiveMasterVolume(*default_output) : 0.0f;
        const bool  master_muted = default_output ? EffectiveMasterMuted(*default_output) : true;

        if (default_output) {
            hits_.Add(mute_rc, HitKind::MasterMute);
            hits_.Add(slider_rc, HitKind::MasterSlider);
        }

        DrawMuteIconButton(
            surf,
            gpu,
            pal_,
            mute_rc,
            master_muted ? IconGlyph::SpeakerMuted : IconGlyph::Speaker,
            master_muted,
            is_hov(HitKind::MasterMute),
            is_prs(HitKind::MasterMute),
            16.0f,
            8.0f);
        if (is_foc(HitKind::MasterMute)) DrawFocusRing(surf, pal_, mute_rc, 8.0f);

        // Outlined 17 DIP signature master thumb (compact = false!)
        DrawVolumeSlider(
            surf,
            pal_,
            slider_rc,
            master_vol,
            0.0f,
            master_muted,
            false,
            is_hov(HitKind::MasterSlider),
            drag_.dragging && drag_.is_master,
            false,
            default_output != nullptr);
        if (is_foc(HitKind::MasterSlider)) DrawFocusRing(surf, pal_, slider_rc.Inset(2.0f, 4.0f), 6.0f);

        wchar_t pct_buf[16]{};
        ::swprintf_s(pct_buf, L"%d%%", static_cast<int>(std::lround(master_vol * 100.0f)));
        DrawTextEllipsis(
            surf,
            gpu,
            pct_rc,
            pct_buf,
            pal_.text_primary,
            12.5f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_TEXT_ALIGNMENT_TRAILING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            false);

        y = slider_rc.Bottom() + 10.0f;
    }

    // ==================== 4. Divider + App Volumes Header + Footer Divider ====================
    DrawRoundedSurface(surf, RectF{ kPadX, y, inner_w, 1.0f }, 0.0f, pal_.border);
    y += 8.0f;

    const float footer_top = h - kPadBottom - kFooterH;
    DrawRoundedSurface(surf, RectF{ kPadX, footer_top - 10.0f, inner_w, 1.0f }, 0.0f, pal_.border);

    DrawTextEllipsis(
        surf,
        gpu,
        RectF{ kPadX, y, inner_w, 18.0f },
        Tr(StrId::AppsSectionTitle),
        pal_.text_secondary,
        12.0f,
        DWRITE_FONT_WEIGHT_SEMI_BOLD);
    y += 24.0f;

    // ==================== 5. Scrollable Apps List Area (Verbatim L930-1655) ====================
    // Scrollbar sits in the outer right margin so app rows & routing drawers always use full inner_w
    apps_viewport_rc_ = RectF{ kPadX, y, inner_w, std::max(36.0f, footer_top - 14.0f - y) };

    const bool  compact    = (cfg_.row_style == 1);
    const float base_rh    = compact ? 38.0f : 54.0f;
    const float header_h   = base_rh - 2.0f;
    const float device_w   = std::max(60.0f, inner_w - kExpandedDeviceInset);

    float total_h = 0.0f;
    if (snap_ && !snap_->apps.empty()) {
        for (const auto& app : snap_->apps) {
            float extra = 0.0f;
            float vis   = 0.0f;
            if (app.pid == expanded_pid_ || (app.pid == collapsing_pid_ && expand_animating_)) {
                extra = ComputeExpandedDrawerHeight(gpu, visible_outputs, device_w);
                const float factor = (app.pid == expanded_pid_)
                    ? (expand_animating_ ? expand_progress_ : 1.0f)
                    : (1.0f - expand_progress_);
                vis = extra * factor;
            }
            total_h += base_rh + vis;
        }
    }
    apps_content_h_ = total_h;
    scroll_y_ = std::clamp(scroll_y_, 0.0f, std::max(0.0f, apps_content_h_ - apps_viewport_rc_.h));

    ID2D1DeviceContext* ctx = surf.Context();
    if (ctx) {
        if (!snap_ || snap_->apps.empty()) {
            DrawTextEllipsis(
                surf,
                gpu,
                RectF{ kPadX, apps_viewport_rc_.y, inner_w, apps_viewport_rc_.h },
                Tr(StrId::NoActiveApps),
                pal_.text_secondary,
                12.0f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            const float row_w = inner_w;

            ctx->PushAxisAlignedClip(apps_viewport_rc_.ToD2D(), D2D1_ANTIALIAS_MODE_ALIASED);
            hits_.PushClip(apps_viewport_rc_);
            float cy = apps_viewport_rc_.y - scroll_y_;

            for (const auto& app : snap_->apps) {
                const bool is_exp  = (app.pid == expanded_pid_);
                const bool is_coll = (app.pid == collapsing_pid_ && expand_animating_);
                float drawer_h = 0.0f;
                if (is_exp || is_coll) {
                    const float full_dh = ComputeExpandedDrawerHeight(gpu, visible_outputs, device_w);
                    const float factor  = is_exp ? (expand_animating_ ? expand_progress_ : 1.0f) : (1.0f - expand_progress_);
                    drawer_h = full_dh * factor;
                }

                const float row_h = base_rh + drawer_h;
                const RectF row_bounds{ apps_viewport_rc_.x, cy, row_w, row_h };
                cy += row_h;

                const float app_peak = ReadAndSmoothPeak(app.pid != 0u ? app.pid : 0xFFFFFFFEu, app.peak_slot, dt_sec);
                if (row_bounds.Bottom() < apps_viewport_rc_.y || row_bounds.y > apps_viewport_rc_.Bottom()) {
                    continue;
                }

                bool is_fg = false;
                if (!app.is_system_sounds && snap_->foreground_pid != 0u) {
                    if (app.pid == snap_->foreground_pid) {
                        is_fg = true;
                    } else {
                        for (uint32_t sib : app.sibling_pids) {
                            if (sib == snap_->foreground_pid) {
                                is_fg = true;
                                break;
                            }
                        }
                    }
                }

                const RectF hrc{ row_bounds.x, row_bounds.y, row_bounds.w, header_h };

                // Verbatim QuickPanelWindow row background: Overlay + 2.5 DIP Accent rail for foreground,
                // SurfaceAlt@0.55 for expanded, airy transparent otherwise!
                if (is_fg) {
                    DrawRoundedSurface(surf, hrc, 8.0f, pal_.overlay);
                    DrawRoundedSurface(surf, RectF{ hrc.x + 1.0f, hrc.y + 6.0f, 2.5f, std::max(8.0f, hrc.h - 12.0f) }, 1.25f, pal_.accent);
                } else if (is_exp) {
                    DrawRoundedSurface(surf, hrc, 8.0f, pal_.surface_alt.WithAlphaFraction(0.55f));
                }

                // Left 30x30 Icon Mute button + 18x18 real icon + 8x8 AccentInverse mute dot
                const RectF ico_btn{ hrc.x + 4.0f, hrc.CenterY() - 15.0f, 30.0f, 30.0f };
                hits_.Add(ico_btn, HitKind::AppMute, app.pid);
                if (is_hov(HitKind::AppMute, app.pid)) {
                    DrawRoundedSurface(surf, ico_btn, 6.0f, pal_.nav_hover);
                }
                if (is_foc(HitKind::AppMute, app.pid)) DrawFocusRing(surf, pal_, ico_btn, 6.0f);

                const RectF ico_box{ ico_btn.CenterX() - 9.0f, ico_btn.CenterY() - 9.0f, 18.0f, 18.0f };
                bool drew_atlas = false;
                if (icons_ && !app.is_system_sounds && !app.icon_path.empty()) {
                    const AtlasUvRect uv = icons_->LookupOrRequest(
                        app.identity_hash != 0u ? app.identity_hash : sr::audio::HashWideInsensitive(app.icon_path.c_str()),
                        app.icon_path);
                    if (uv.valid && icons_->AtlasBitmap()) {
                        ctx->DrawBitmap(
                            icons_->AtlasBitmap(),
                            ico_box.ToD2D(),
                            1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                            D2D1::RectF(uv.left, uv.top, uv.right, uv.bottom));
                        drew_atlas = true;
                    }
                }
                const std::wstring_view app_name = app.is_system_sounds
                    ? Tr(StrId::SystemSounds)
                    : (app.display_name.empty() ? std::wstring_view(app.process_name) : std::wstring_view(app.display_name));

                if (!drew_atlas) {
                    if (app.is_system_sounds) {
                        DrawVectorIcon(surf, gpu, ico_box, IconGlyph::Speaker, pal_.text_primary, 1.8f);
                    } else {
                        wchar_t first_ch = app_name.empty() ? L'\u266A' : app_name[0];
                        if (first_ch >= L'a' && first_ch <= L'z') {
                            first_ch = static_cast<wchar_t>(first_ch - (L'a' - L'A'));
                        }
                        wchar_t ch[2] = { first_ch, L'\0' };
                        DrawTextEllipsis(surf, gpu, ico_box, ch, pal_.text_primary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                }

                // Verbatim 8x8 (r=4) AccentInverse mute dot at top-right of icon button
                if (app.render_muted) {
                    if (auto* b = surf.SolidBrush(ToD2DColor(pal_.accent_inverse))) {
                        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ico_btn.Right() - 5.0f, ico_btn.y + 6.0f), 4.0f, 4.0f), b);
                    }
                }

                // Right Expand button (32x32 standard / 32x20 compact)
                const bool routable = !app.is_system_sounds && app.pid != 0u;
                const float exp_w = 32.0f;
                const float exp_h = compact ? 20.0f : 32.0f;
                const RectF exp_rc{ hrc.Right() - exp_w - 2.0f, hrc.CenterY() - exp_h * 0.5f, exp_w, exp_h };
                if (routable) {
                    hits_.Add(exp_rc, HitKind::AppRowExpand, app.pid);
                    const bool eh = is_hov(HitKind::AppRowExpand, app.pid);
                    const bool ep = is_prs(HitKind::AppRowExpand, app.pid);
                    if (is_exp || ep) DrawRoundedSurface(surf, exp_rc, 6.0f, pal_.nav_selected);
                    else if (eh)      DrawRoundedSurface(surf, exp_rc, 6.0f, pal_.nav_hover);
                    if (is_foc(HitKind::AppRowExpand, app.pid)) DrawFocusRing(surf, pal_, exp_rc, 6.0f);

                    DrawVectorIcon(
                        surf,
                        gpu,
                        RectF{ exp_rc.CenterX() - 5.5f, exp_rc.CenterY() - 5.5f, 11.0f, 11.0f },
                        IconGlyph::ChevronDown,
                        is_exp ? pal_.accent : pal_.text_secondary,
                        1.8f,
                        is_exp ? 180.0f : 0.0f);
                }

                // Middle area: slider + (standard) name with routed output suffix
                const float mid_x = ico_btn.Right() + 4.0f;
                const float mid_w = std::max(40.0f, (routable ? (exp_rc.x - 6.0f) : (hrc.Right() - 8.0f)) - mid_x);
                const float app_vol = EffectiveAppVolume(app);

                if (compact) {
                    const RectF sl_rc{ mid_x, hrc.CenterY() - 16.0f, mid_w, 32.0f };
                    hits_.Add(sl_rc, HitKind::AppSlider, app.pid);
                    DrawVolumeSlider(
                        surf,
                        pal_,
                        sl_rc,
                        app_vol,
                        app_peak,
                        app.render_muted,
                        cfg_.show_peak_meter,
                        is_hov(HitKind::AppSlider, app.pid),
                        drag_.dragging && !drag_.is_master && drag_.pid == app.pid,
                        true,
                        true);
                    if (is_foc(HitKind::AppSlider, app.pid)) DrawFocusRing(surf, pal_, sl_rc.Inset(1.0f, 5.0f), 6.0f);
                } else {
                    std::wstring full_title(app_name);
                    if (!app.routed_render_id.empty()) {
                        const std::wstring out_short = ResolveRouteShortName(cfg_, snap_->render_endpoints, app.routed_render_id);
                        if (!out_short.empty()) {
                            full_title += L" \u00B7 ";
                            full_title += out_short;
                        }
                    }

                    // Diagnostic pill if flags present (matching QuickPanelWindow.cs L1564-1580)
                    float diag_reserved = 0.0f;
                    if (app.diagnostics != sr::audio::DiagnosticFlags::None) {
                        const bool is_err = sr::audio::HasFlag(app.diagnostics, sr::audio::DiagnosticFlags::DeviceInExclusiveUse);
                        const UiColor tone = is_err ? pal_.danger : pal_.warning;
                        const RectF drc{ mid_x + mid_w - 22.0f, hrc.y + 2.5f, 18.0f, 15.0f };
                        DrawRoundedSurface(surf, drc, 7.5f, tone.WithAlpha(pal_.dark ? 0.16f : 0.11f), tone.WithAlpha(0.72f), 0.9f);
                        DrawTextEllipsis(surf, gpu, drc, L"!", tone, 9.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER);
                        diag_reserved = 24.0f;
                    }

                    const RectF name_rc{ mid_x + 6.0f, hrc.y + 2.0f, std::max(20.0f, mid_w - 12.0f - diag_reserved), 16.0f };
                    DrawTextEllipsis(
                        surf,
                        gpu,
                        name_rc,
                        full_title,
                        pal_.text_primary,
                        11.5f,
                        is_fg ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD);

                    const RectF sl_rc{ mid_x, hrc.y + 18.0f, mid_w, 32.0f };
                    hits_.Add(sl_rc, HitKind::AppSlider, app.pid);
                    DrawVolumeSlider(
                        surf,
                        pal_,
                        sl_rc,
                        app_vol,
                        app_peak,
                        app.render_muted,
                        cfg_.show_peak_meter,
                        is_hov(HitKind::AppSlider, app.pid),
                        drag_.dragging && !drag_.is_master && drag_.pid == app.pid,
                        true,
                        true);
                    if (is_foc(HitKind::AppSlider, app.pid)) DrawFocusRing(surf, pal_, sl_rc.Inset(1.0f, 5.0f), 6.0f);
                }

                // Inline animated expandable playback routing drawer (Speaker 12x12 + "播放", 3-state pills)
                if (drawer_h > 4.0f && routable) {
                    const float reveal_top = hrc.Bottom() + 2.0f;
                    const RectF reveal_rc{ row_bounds.x, reveal_top, row_bounds.w, std::max(0.0f, row_bounds.Bottom() - reveal_top) };
                    ctx->PushAxisAlignedClip(reveal_rc.ToD2D(), D2D1_ANTIALIAS_MODE_ALIASED);

                    const float dev_x = row_bounds.x + kExpandedDeviceInset;
                    float dy = hrc.Bottom() + 4.0f;

                    DrawVectorIcon(surf, gpu, RectF{ dev_x, dy + 2.0f, 12.0f, 12.0f }, IconGlyph::Speaker, pal_.text_secondary, 1.8f);
                    DrawTextEllipsis(surf, gpu, RectF{ dev_x + 16.0f, dy, std::max(10.0f, device_w - 16.0f), 16.0f },
                                     Tr(StrId::RouteOutputLabel), pal_.text_secondary, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
                    dy += 20.0f;

                    constexpr float btn_h = 26.0f;
                    constexpr float gap_x = 5.0f;
                    constexpr float gap_y = 5.0f;
                    float px = dev_x;
                    const HitKind hk = HitKind::AppRouteOutput;

                    // First pill (-1): System Output ("系统输出")
                    {
                        const std::wstring lbl = ShortDeviceName(Tr(StrId::FollowSystemDefault));
                        const float bw = MeasureDevicePillWidth(gpu, lbl, device_w);
                        const RectF pr{ px, dy, bw, btn_h };
                        const RoutePillState st = app.routed_render_id.empty() ? RoutePillState::Native : RoutePillState::Normal;
                        if (is_exp) hits_.Add(pr, hk, app.pid, -1);
                        DrawDeviceRoutePill(surf, gpu, pal_, pr, lbl, st, is_hov(hk, app.pid, -1), is_prs(hk, app.pid, -1));
                        if (is_foc(hk, app.pid, -1)) DrawFocusRing(surf, pal_, pr, 7.0f);
                        px += bw + gap_x;
                    }

                    // Visible playback devices (Native primary / Mirror forwarding / Normal)
                    for (size_t ei = 0; ei < visible_outputs.size(); ++ei) {
                        const auto* ep = visible_outputs[ei];
                        const std::wstring lbl = ShortDeviceName(EndpointDisplayName(cfg_, *ep));
                        const float bw = MeasureDevicePillWidth(gpu, lbl, device_w);
                        if (px > dev_x && px + bw > dev_x + device_w) {
                            px = dev_x;
                            dy += btn_h + gap_y;
                        }
                        const RectF pr{ px, dy, bw, btn_h };
                        const bool is_native = !app.routed_render_id.empty() && WideEqCI(app.routed_render_id, ep->id);
                        const bool is_mirror = !is_native && AppHasMirrorSink(app, ep->id);
                        const RoutePillState st = is_native ? RoutePillState::Native
                                                : (is_mirror ? RoutePillState::Mirror : RoutePillState::Normal);
                        const int32_t sid = static_cast<int32_t>(ei);
                        if (is_exp) hits_.Add(pr, hk, app.pid, sid);
                        DrawDeviceRoutePill(surf, gpu, pal_, pr, lbl, st, is_hov(hk, app.pid, sid), is_prs(hk, app.pid, sid));
                        if (is_foc(hk, app.pid, sid)) DrawFocusRing(surf, pal_, pr, 7.0f);
                        px += bw + gap_x;
                    }

                    ctx->PopAxisAlignedClip();
                }
            }

            hits_.PopClip();
            ctx->PopAxisAlignedClip();

            if (apps_content_h_ > apps_viewport_rc_.h + 0.5f) {
                const RectF sb_rc{ w - 11.0f, apps_viewport_rc_.y + 2.0f, 9.0f, apps_viewport_rc_.h - 4.0f };
                hits_.Add(sb_rc, HitKind::ScrollbarTrack);
                DrawScrollbar(
                    surf,
                    pal_,
                    sb_rc,
                    apps_content_h_,
                    apps_viewport_rc_.h,
                    scroll_y_,
                    is_hov(HitKind::ScrollbarTrack),
                    win_drag_ == WindowDragKind::Scrollbar);
            }
        }
    }

    // ==================== 6. Footer Toolbar (Verbatim QuickPanelWindow.RenderFooterBar) ====================
    {
        constexpr float gap = 6.0f;
        const bool any_mic  = snap_ && snap_->any_mic_present;
        const bool mic_mute = snap_ && snap_->all_mics_muted;

        const std::wstring_view mic_lbl  = Tr(StrId::Microphone);
        const std::wstring_view main_lbl = Tr(StrId::TabMiniSettings);

        const float avail = std::max(0.0f, inner_w - gap);
        float mic_w  = std::ceil(MeasureTextWidthDip(gpu, mic_lbl, 12.0f)) + 16.0f;
        float main_w = std::ceil(MeasureTextWidthDip(gpu, main_lbl, 12.0f)) + 16.0f;
        const float sum   = mic_w + main_w;
        const float spare = std::max(0.0f, avail - sum) * 0.5f;
        const float sc    = (sum > 0.0f) ? std::min(1.0f, avail / sum) : 1.0f;
        mic_w  = mic_w * sc + spare;
        main_w = main_w * sc + spare;

        const RectF mic_rc{ kPadX, footer_top, mic_w, kFooterH };
        const RectF set_rc{ mic_rc.Right() + gap, footer_top, main_w, kFooterH };

        auto draw_tool_btn = [&](RectF r, HitKind hk, std::wstring_view lbl, bool enabled, bool active) {
            if (enabled) hits_.Add(r, hk);
            const bool hov = enabled && is_hov(hk);
            const bool prs = enabled && is_prs(hk);
            UiColor fill{ 0, 0, 0, 0 };
            if (prs || active) fill = pal_.nav_selected;
            else if (hov)      fill = pal_.nav_hover;
            const UiColor bd = active ? pal_.accent : pal_.border;
            DrawRoundedSurface(surf, r, 8.0f, fill, bd, 1.0f);
            UiColor ink = active ? (pal_.dark ? pal_.text_primary : pal_.accent) : pal_.text_secondary;
            if (!enabled) ink = ink.WithAlphaFraction(0.5f);
            DrawTextEllipsis(surf, gpu, r.Inset(4.0f, 0.0f), lbl, ink, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
            if (is_foc(hk)) DrawFocusRing(surf, pal_, r, 8.0f);
        };

        draw_tool_btn(mic_rc, HitKind::GlobalMicMute, mic_lbl, any_mic, mic_mute && any_mic);
        draw_tool_btn(set_rc, HitKind::OpenSettings, main_lbl, true, settings_panel_open_);
    }
}

void QuickPanel::DispatchSliderDragValue(float x_dip) noexcept {
    const float val = VolumeSliderValueFromX(drag_.slider_rect, x_dip, !drag_.is_master);
    drag_.optimistic_val   = val;
    drag_.drag_version     = next_drag_ver_++;
    drag_.holding_guard    = true;
    drag_.guard_until_tick = ::GetTickCount64() + kDragGuardTimeoutMs;

    if (drag_.is_master) {
        if (cb_.on_set_endpoint_volume && !drag_.endpoint_id.empty()) {
            cb_.on_set_endpoint_volume(cb_ctx_, drag_.endpoint_id.c_str(), sr::audio::DataFlow::Render, val, sr::audio::MuteOp::Unchanged, drag_.drag_version);
        }
    } else {
        if (cb_.on_set_app_volume && drag_.pid != 0u) {
            cb_.on_set_app_volume(cb_ctx_, drag_.pid, val, sr::audio::MuteOp::Unchanged, drag_.drag_version);
        }
    }
    InvalidateRender();
}

void QuickPanel::OnPointerMove(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    if (drag_.dragging) {
        DispatchSliderDragValue(x_dip);
        return;
    }

    if (win_drag_ == WindowDragKind::ResizeTop || win_drag_ == WindowDragKind::ResizeBottom) {
        POINT cur{};
        ::GetCursorPos(&cur);
        const int dy = cur.y - drag_start_screen_.y;
        const int min_h_px = DipToPx(kMinHeightDip);
        const int max_h_px = DipToPx(kMaxHeightDip);

        RECT work{ 0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN) };
        HMONITOR mon = ::MonitorFromRect(&drag_start_rect_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
            work = mi.rcWork;
        }

        RECT nr = drag_start_rect_;
        if (win_drag_ == WindowDragKind::ResizeTop) {
            const int avail_top = std::max(min_h_px, static_cast<int>(drag_start_rect_.bottom - work.top));
            const int eff_max   = std::min(max_h_px, avail_top);
            const int new_h = std::clamp(static_cast<int>(drag_start_rect_.bottom - (drag_start_rect_.top + dy)), min_h_px, eff_max);
            nr.top = drag_start_rect_.bottom - new_h;
        } else {
            const int avail_bot = std::max(min_h_px, static_cast<int>(work.bottom - drag_start_rect_.top));
            const int eff_max   = std::min(max_h_px, avail_bot);
            const int new_h = std::clamp(static_cast<int>((drag_start_rect_.bottom + dy) - drag_start_rect_.top), min_h_px, eff_max);
            nr.bottom = drag_start_rect_.top + new_h;
        }
        MoveResize(nr.left, nr.top, nr.right - nr.left, nr.bottom - nr.top);
        (void)RenderIfNeeded(true, false);
        if (cb_.on_geometry_changed) cb_.on_geometry_changed(cb_ctx_);
        return;
    }

    if (win_drag_ == WindowDragKind::MoveWindow) {
        POINT cur{};
        ::GetCursorPos(&cur);
        const int w_px = drag_start_rect_.right - drag_start_rect_.left;
        const int h_px = drag_start_rect_.bottom - drag_start_rect_.top;
        int nx = drag_start_rect_.left + (cur.x - drag_start_screen_.x);
        int ny = drag_start_rect_.top + (cur.y - drag_start_screen_.y);

        HMONITOR mon = ::MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
            const RECT& work = mi.rcWork;
            nx = std::clamp(nx, static_cast<int>(work.left), std::max(static_cast<int>(work.left), static_cast<int>(work.right) - w_px));
            ny = std::clamp(ny, static_cast<int>(work.top), std::max(static_cast<int>(work.top), static_cast<int>(work.bottom) - h_px));
        }
        MoveResize(nx, ny, w_px, h_px);
        if (cb_.on_geometry_changed) cb_.on_geometry_changed(cb_ctx_);
        return;
    }

    if (win_drag_ == WindowDragKind::Scrollbar) {
        const float max_scroll = std::max(0.0f, apps_content_h_ - apps_viewport_rc_.h);
        if (max_scroll > 0.0f && apps_viewport_rc_.h > 1.0f) {
            const float track_h = std::max(1.0f, apps_viewport_rc_.h - 4.0f);
            const float thumb_h = std::min(track_h, std::max(28.0f, track_h * (apps_viewport_rc_.h / apps_content_h_)));
            const float usable  = std::max(1.0f, track_h - thumb_h);
            const float frac    = std::clamp((y_dip - (apps_viewport_rc_.y + 2.0f) - thumb_h * 0.5f) / usable, 0.0f, 1.0f);
            scroll_y_ = frac * max_scroll;
            InvalidateRender();
        }
        return;
    }

    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    const bool changed = (hit == nullptr) != (!has_hover_) || (hit != nullptr && !hit->SameTarget(hover_item_));
    if (changed) {
        if (hit != nullptr) {
            hover_item_ = *hit;
            has_hover_  = true;
        } else {
            has_hover_ = false;
        }
        InvalidateRender();
    }
}

void QuickPanel::OnPointerLeave() noexcept {
    if (has_hover_) {
        has_hover_ = false;
        InvalidateRender();
    }
}

void QuickPanel::OnLButtonDown(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    show_focus_ = false;

    if (reposition_mode_) {
        win_drag_ = WindowDragKind::MoveWindow;
        ::GetCursorPos(&drag_start_screen_);
        ::GetWindowRect(hwnd_, &drag_start_rect_);
        ::SetCapture(hwnd_);
        return;
    }

    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (hit == nullptr) return;

    if (hit->kind == HitKind::MasterCombo && combo_popup_open_) {
        if (cb_.on_close_master_combo) {
            cb_.on_close_master_combo(cb_ctx_);
        }
        has_pressed_ = false;
        return;
    }

    pressed_item_ = *hit;
    has_pressed_  = true;

    if (hit->kind == HitKind::ResizeGripTop || hit->kind == HitKind::ResizeGripBottom) {
        win_drag_ = (hit->kind == HitKind::ResizeGripTop) ? WindowDragKind::ResizeTop : WindowDragKind::ResizeBottom;
        ::GetCursorPos(&drag_start_screen_);
        ::GetWindowRect(hwnd_, &drag_start_rect_);
        ::SetCapture(hwnd_);
        return;
    }

    if (hit->kind == HitKind::ScrollbarTrack) {
        win_drag_ = WindowDragKind::Scrollbar;
        ::SetCapture(hwnd_);
        OnPointerMove(x_dip, y_dip, 0);
        return;
    }

    if (hit->kind == HitKind::MasterSlider && snap_) {
        std::wstring def_id = snap_->default_render_id;
        if (def_id.empty() && !snap_->render_endpoints.empty()) def_id = snap_->render_endpoints[0].id;
        if (!def_id.empty()) {
            drag_.dragging    = true;
            drag_.is_master   = true;
            drag_.pid         = 0;
            drag_.endpoint_id = std::move(def_id);
            drag_.slider_rect = hit->rect;
            if (cb_.on_begin_endpoint_drag) {
                cb_.on_begin_endpoint_drag(cb_ctx_);
            }
            ::SetCapture(hwnd_);
            DispatchSliderDragValue(x_dip);
        }
        return;
    }

    if (hit->kind == HitKind::AppSlider) {
        drag_.dragging    = true;
        drag_.is_master   = false;
        drag_.pid         = hit->id;
        drag_.endpoint_id.clear();
        drag_.slider_rect = hit->rect;
        ::SetCapture(hwnd_);
        DispatchSliderDragValue(x_dip);
        return;
    }

    InvalidateRender();
}

void QuickPanel::OnHidePanel() noexcept {
    last_frame_qpc_ = 0;
    has_pressed_    = false;
    has_hover_      = false;
    win_drag_       = WindowDragKind::None;
    if (drag_.dragging) {
        const bool was_master = drag_.is_master;
        drag_.dragging = false;
        if (was_master && cb_.on_end_endpoint_drag) {
            cb_.on_end_endpoint_drag(cb_ctx_);
        }
    }
}

void QuickPanel::OnDpiChanged(float new_dpi) noexcept {
    if (win_drag_ == WindowDragKind::MoveWindow && new_dpi > 0.0f) {
        // Keep drag_start_rect_ width/height scaled to the new monitor's DPI so moving across
        // mixed-DPI monitors never shrinks or bloats the panel back to the old monitor's pixels.
        const float scale = new_dpi / 96.0f;
        const float h_dip = std::clamp(static_cast<float>(cfg_.panel_height_dip), kMinHeightDip, kMaxHeightDip);
        const int new_w_px = std::max(240, static_cast<int>(std::lround(kPanelWidthDip * scale)));
        const int new_h_px = std::max(240, static_cast<int>(std::lround(h_dip * scale)));
        drag_start_rect_.right  = drag_start_rect_.left + new_w_px;
        drag_start_rect_.bottom = drag_start_rect_.top + new_h_px;
    }
}

void QuickPanel::OnCaptureLost() noexcept {
    has_pressed_ = false;
    const auto prev_drag = win_drag_;
    win_drag_ = WindowDragKind::None;
    if ((prev_drag == WindowDragKind::ResizeTop || prev_drag == WindowDragKind::ResizeBottom) &&
        hwnd_ != nullptr && cb_.on_height_committed) {
        RECT cur_rc{};
        ::GetWindowRect(hwnd_, &cur_rc);
        const int h_dip = static_cast<int>(std::lround(PxToDip(cur_rc.bottom - cur_rc.top)));
        cb_.on_height_committed(cb_ctx_, std::clamp(h_dip, static_cast<int>(kMinHeightDip), static_cast<int>(kMaxHeightDip)));
    }
    if (drag_.dragging) OnLButtonUp(0, 0, 0);
}

void QuickPanel::OnLButtonUp(float x_dip, float y_dip, WPARAM keys) noexcept {
    if (drag_.dragging) {
        const bool was_master  = drag_.is_master;
        drag_.dragging         = false;
        drag_.guard_until_tick = ::GetTickCount64() + kDragGuardTimeoutMs;
        has_pressed_           = false;
        if (::GetCapture() == hwnd_) ::ReleaseCapture();
        if (was_master && cb_.on_end_endpoint_drag) {
            cb_.on_end_endpoint_drag(cb_ctx_);
        }
        InvalidateRender();
        return;
    }

    if (win_drag_ != WindowDragKind::None || reposition_mode_) {
        const auto prev_drag = win_drag_;
        const bool was_reposition = reposition_mode_;
        win_drag_    = WindowDragKind::None;
        has_pressed_ = false;
        if (::GetCapture() == hwnd_) ::ReleaseCapture();

        RECT cur_rc{};
        ::GetWindowRect(hwnd_, &cur_rc);
        if ((prev_drag == WindowDragKind::ResizeTop || prev_drag == WindowDragKind::ResizeBottom) && cb_.on_height_committed) {
            const int h_dip = static_cast<int>(std::lround(PxToDip(cur_rc.bottom - cur_rc.top)));
            cb_.on_height_committed(cb_ctx_, std::clamp(h_dip, static_cast<int>(kMinHeightDip), static_cast<int>(kMaxHeightDip)));
        } else if ((prev_drag == WindowDragKind::MoveWindow || was_reposition) && cb_.on_custom_pos_committed) {
            // Divide by primary monitor DPI scale to stay 100% consistent with ComputeTaskbarAnchoredRect.
            // Preserve negative coordinates for monitors positioned left of / above the primary display.
            const float primary_scale = PrimaryMonitorDpiScale();
            int x_dip_pos = static_cast<int>(std::lround(static_cast<float>(cur_rc.left) / primary_scale));
            int y_dip_pos = static_cast<int>(std::lround(static_cast<float>(cur_rc.top) / primary_scale));
            if (x_dip_pos == -1 && y_dip_pos == -1) {
                x_dip_pos = 0; // Avoid colliding with legacy (-1, -1) unset sentinel
            }
            reposition_mode_ = false;
            cb_.on_custom_pos_committed(cb_ctx_, x_dip_pos, y_dip_pos);
            InvalidateRender();
        }
        return;
    }

    const bool had_press = has_pressed_;
    const HitItem prev_press = pressed_item_;
    has_pressed_ = false;

    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (!had_press || hit == nullptr || !hit->SameTarget(prev_press)) {
        InvalidateRender();
        return;
    }
    const bool ctrl_down = ((keys & MK_CONTROL) != 0) || ((::GetKeyState(VK_CONTROL) & 0x8000) != 0);
    ActivateHitItem(*hit, ctrl_down);
}

void QuickPanel::ActivateHitItem(const HitItem& hit, bool ctrl_down) noexcept {
    switch (hit.kind) {
    case HitKind::TitlePin:
        pinned_ = !pinned_;
        InvalidateRender();
        break;
    case HitKind::ClearToast:
        ClearToast();
        break;
    case HitKind::ToggleExtra:
        if (cb_.on_toggle_device_panel) cb_.on_toggle_device_panel(cb_ctx_);
        break;
    case HitKind::OpenSettings:
        if (cb_.on_toggle_settings_panel) cb_.on_toggle_settings_panel(cb_ctx_);
        break;
    case HitKind::GlobalMicMute:
        if (cb_.on_toggle_global_mic_mute) cb_.on_toggle_global_mic_mute(cb_ctx_);
        break;
    case HitKind::MasterCombo:
        if (cb_.on_open_master_combo) {
            POINT tl{ DipToPx(hit.rect.x), DipToPx(hit.rect.y) };
            POINT br{ DipToPx(hit.rect.Right()), DipToPx(hit.rect.Bottom()) };
            ::ClientToScreen(hwnd_, &tl);
            ::ClientToScreen(hwnd_, &br);
            cb_.on_open_master_combo(cb_ctx_, RECT{ tl.x, tl.y, br.x, br.y }, hit.rect.w);
        }
        break;
    case HitKind::MasterMute:
        if (snap_ && cb_.on_set_endpoint_volume) {
            std::wstring id = snap_->default_render_id;
            if (id.empty() && !snap_->render_endpoints.empty()) id = snap_->render_endpoints[0].id;
            if (!id.empty()) {
                cb_.on_set_endpoint_volume(cb_ctx_, id.c_str(), sr::audio::DataFlow::Render, -1.0f, sr::audio::MuteOp::Toggle, 0);
            }
        }
        break;
    case HitKind::AppMute:
        if (cb_.on_set_app_volume) {
            cb_.on_set_app_volume(cb_ctx_, hit.id, -1.0f, sr::audio::MuteOp::Toggle, 0);
        }
        break;
    case HitKind::AppRowExpand:
        if (expanded_pid_ == hit.id) {
            collapsing_pid_     = expanded_pid_;
            expanded_pid_       = 0;
            expand_duration_ms_ = kCollapseDurationMs;
        } else {
            collapsing_pid_     = expanded_pid_;
            expanded_pid_       = hit.id;
            expand_duration_ms_ = kExpandDurationMs;
        }
        expand_start_qpc_ = QueryQpcNow();
        expand_animating_ = true;
        expand_progress_  = 0.0f;
        InvalidateRender();
        break;
    case HitKind::AppRouteOutput: {
        if (!snap_) break;
        const sr::audio::AppAudioInfo* app = nullptr;
        for (const auto& entry : snap_->apps) {
            if (entry.pid == hit.id) { app = &entry; break; }
        }
        if (!app) break;
        const auto* app_key = app->app_identity_key.c_str();
        if (hit.sub_id < 0) {
            if (cb_.on_set_app_route) {
                cb_.on_set_app_route(cb_ctx_, hit.id, sr::audio::DataFlow::Render, L"", app_key);
            }
            break;
        }
        const auto idx = static_cast<size_t>(hit.sub_id);
        // Use the same visible order and all-hidden fallback as the drawer.
        const sr::audio::EndpointInfo* target = nullptr;
        size_t count = 0;
        for (const auto& ep : snap_->render_endpoints) {
            if (ep.available && !IsEndpointHidden(cfg_, ep.id) && count++ == idx) {
                target = &ep;
                break;
            }
        }
        if (!count) {
            for (const auto& ep : snap_->render_endpoints) {
                if (ep.available && count++ == idx) { target = &ep; break; }
            }
        }
        if (!target) break;
        if (ctrl_down) {
            const auto& primary = app->routed_render_id.empty() ? snap_->default_render_id : app->routed_render_id;
            // An existing mirror may temporarily coincide with the native
            // output after hotplug. Allow deselecting it while suspended.
            if (cb_.on_toggle_app_mirror &&
                (!WideEqCI(target->id, primary) || AppHasMirrorSink(*app, target->id))) {
                cb_.on_toggle_app_mirror(cb_ctx_, hit.id, target->id.c_str());
            }
        } else if (cb_.on_set_app_route) {
            cb_.on_set_app_route(cb_ctx_, hit.id, sr::audio::DataFlow::Render, target->id.c_str(), app_key);
        }
        break;
    }
    default:
        break;
    }
}

void QuickPanel::OnRButtonUp(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    // Verbatim QuickPanelWindow.cs: right-click cancels Adjust Position mode & restores original position!
    if (reposition_mode_) {
        CancelRepositionMode();
        return;
    }

    if (!snap_) return;
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (hit == nullptr) return;

    if (hit->kind == HitKind::AppRouteOutput && hit->sub_id >= 0) {
        ActivateHitItem(*hit, true);
        return;
    }

    if (!cb_.on_open_volume_preset) return;

    POINT screen_pt{ DipToPx(x_dip), DipToPx(y_dip) };
    ::ClientToScreen(hwnd_, &screen_pt);

    if (hit->kind == HitKind::MasterSlider || hit->kind == HitKind::MasterMute) {
        const sr::audio::EndpointInfo* def_ep = nullptr;
        for (const auto& ep : snap_->render_endpoints) {
            if (WideEqCI(ep.id, snap_->default_render_id)) {
                def_ep = &ep;
                break;
            }
        }
        if (!def_ep && !snap_->render_endpoints.empty()) def_ep = &snap_->render_endpoints[0];
        if (def_ep) {
            cb_.on_open_volume_preset(
                cb_ctx_, screen_pt, true, 0, def_ep->id.c_str(),
                EffectiveMasterVolume(*def_ep), EffectiveMasterMuted(*def_ep));
        }
    } else if (hit->kind == HitKind::AppSlider || hit->kind == HitKind::AppMute) {
        for (const auto& app : snap_->apps) {
            if (app.pid == hit->id) {
                cb_.on_open_volume_preset(
                    cb_ctx_, screen_pt, false, app.pid, L"",
                    EffectiveAppVolume(app), app.render_muted);
                break;
            }
        }
    }
}

void QuickPanel::OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM /*keys*/) noexcept {
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    const int step = std::clamp(cfg_.volume_step, 1, 20) * ((delta > 0) ? 1 : -1);

    if (hit && hit->kind == HitKind::MasterSlider && snap_ && cb_.on_set_endpoint_volume) {
        const sr::audio::EndpointInfo* def_ep = nullptr;
        for (const auto& ep : snap_->render_endpoints) {
            if (WideEqCI(ep.id, snap_->default_render_id)) {
                def_ep = &ep;
                break;
            }
        }
        if (!def_ep && !snap_->render_endpoints.empty()) def_ep = &snap_->render_endpoints[0];
        if (def_ep) {
            const float next = std::clamp(EffectiveMasterVolume(*def_ep) + static_cast<float>(step) * 0.01f, 0.0f, 1.0f);
            cb_.on_set_endpoint_volume(cb_ctx_, def_ep->id.c_str(), sr::audio::DataFlow::Render, next, sr::audio::MuteOp::Unchanged, next_drag_ver_++);
            return;
        }
    } else if (hit && hit->kind == HitKind::AppSlider && snap_ && cb_.on_set_app_volume) {
        for (const auto& app : snap_->apps) {
            if (app.pid == hit->id) {
                const float next = std::clamp(EffectiveAppVolume(app) + static_cast<float>(step) * 0.01f, 0.0f, 1.0f);
                const uint32_t ver = next_drag_ver_++;
                drag_.is_master        = false;
                drag_.pid              = app.pid;
                drag_.optimistic_val   = next;
                drag_.drag_version     = ver;
                drag_.holding_guard    = true;
                drag_.guard_until_tick = ::GetTickCount64() + kDragGuardTimeoutMs;
                cb_.on_set_app_volume(cb_ctx_, app.pid, next, sr::audio::MuteOp::Unchanged, ver);
                InvalidateRender();
                return;
            }
        }
    }

    const float max_scroll = std::max(0.0f, apps_content_h_ - apps_viewport_rc_.h);
    if (max_scroll > 0.0f) {
        scroll_y_ = std::clamp(scroll_y_ - (static_cast<float>(delta) / 120.0f) * 48.0f, 0.0f, max_scroll);
        InvalidateRender();
    }
}

void QuickPanel::MoveKeyboardFocus(bool reverse) noexcept {
    std::vector<HitItem> order;
    for (const auto& it : hits_.Items()) {
        if (IsFocusableHit(it.kind)) order.push_back(it);
    }
    if (order.empty()) return;

    int idx = -1;
    if (show_focus_) {
        for (size_t i = 0; i < order.size(); ++i) {
            if (order[i].SameTarget(focus_item_)) {
                idx = static_cast<int>(i);
                break;
            }
        }
    }
    const int n = static_cast<int>(order.size());
    if (idx < 0 && reverse) idx = 0;
    const int next = (idx + n + (reverse ? -1 : 1)) % n;
    focus_item_ = order[static_cast<size_t>(next)];
    show_focus_ = true;
    InvalidateRender();
}

bool QuickPanel::AdjustFocusedSliderByPercent(int delta_pct, bool absolute) noexcept {
    if (!show_focus_ || !snap_) return false;

    if (focus_item_.kind == HitKind::MasterSlider && cb_.on_set_endpoint_volume) {
        const sr::audio::EndpointInfo* def_ep = nullptr;
        for (const auto& ep : snap_->render_endpoints) {
            if (WideEqCI(ep.id, snap_->default_render_id)) { def_ep = &ep; break; }
        }
        if (!def_ep && !snap_->render_endpoints.empty()) def_ep = &snap_->render_endpoints[0];
        if (!def_ep) return false;
        const float cur  = EffectiveMasterVolume(*def_ep);
        const float next = std::clamp(absolute ? (static_cast<float>(delta_pct) * 0.01f) : (cur + static_cast<float>(delta_pct) * 0.01f), 0.0f, 1.0f);
        cb_.on_set_endpoint_volume(cb_ctx_, def_ep->id.c_str(), sr::audio::DataFlow::Render, next, sr::audio::MuteOp::Unchanged, next_drag_ver_++);
        return true;
    }

    if (focus_item_.kind == HitKind::AppSlider && cb_.on_set_app_volume) {
        for (const auto& app : snap_->apps) {
            if (app.pid == focus_item_.id) {
                const float cur  = EffectiveAppVolume(app);
                const float next = std::clamp(absolute ? (static_cast<float>(delta_pct) * 0.01f) : (cur + static_cast<float>(delta_pct) * 0.01f), 0.0f, 1.0f);
                const uint32_t ver = next_drag_ver_++;
                drag_.is_master        = false;
                drag_.pid              = app.pid;
                drag_.optimistic_val   = next;
                drag_.drag_version     = ver;
                drag_.holding_guard    = true;
                drag_.guard_until_tick = ::GetTickCount64() + kDragGuardTimeoutMs;
                cb_.on_set_app_volume(cb_ctx_, app.pid, next, sr::audio::MuteOp::Unchanged, ver);
                InvalidateRender();
                return true;
            }
        }
    }
    return false;
}

void QuickPanel::OnKeyDown(WPARAM vk, LPARAM /*lparam*/) noexcept {
    if (vk == VK_TAB) {
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
        MoveKeyboardFocus(shift);
        return;
    }

    if (show_focus_) {
        // Verbatim QuickPanelWindow.PanelSliderKeyDelta
        if (vk == VK_LEFT || vk == VK_DOWN)   { if (AdjustFocusedSliderByPercent(-1)) return; }
        if (vk == VK_RIGHT || vk == VK_UP)    { if (AdjustFocusedSliderByPercent(1))  return; }
        if (vk == VK_PRIOR)                   { if (AdjustFocusedSliderByPercent(10)) return; }
        if (vk == VK_NEXT)                    { if (AdjustFocusedSliderByPercent(-10)) return; }
        if (vk == VK_HOME)                    { if (AdjustFocusedSliderByPercent(0, true)) return; }
        if (vk == VK_END)                     { if (AdjustFocusedSliderByPercent(100, true)) return; }
        if (vk == VK_RETURN || vk == VK_SPACE) {
            ActivateHitItem(focus_item_);
            return;
        }
    }
}

void QuickPanel::OnEscapePressed() noexcept {
    if (combo_popup_open_) {
        if (cb_.on_close_master_combo) {
            cb_.on_close_master_combo(cb_ctx_);
        }
        return;
    }
    if (reposition_mode_) {
        CancelRepositionMode();
        return;
    }
    if (cb_.on_close_requested) {
        cb_.on_close_requested(cb_ctx_);
    }
}

void QuickPanel::OnCustomMessage(UINT msg, WPARAM /*wParam*/, LPARAM lParam, bool& handled, LRESULT& result) noexcept {
    if (msg == WM_MOUSEACTIVATE && combo_popup_open_) {
        const UINT mouse_msg = HIWORD(lParam);
        if (mouse_msg == WM_LBUTTONDOWN || mouse_msg == WM_LBUTTONDBLCLK) {
            POINT pt{};
            if (::GetCursorPos(&pt) != FALSE && ::ScreenToClient(hwnd_, &pt) != FALSE) {
                const HitItem* hit = hits_.HitTest(PxToDip(pt.x), PxToDip(pt.y));
                if (hit != nullptr && hit->kind == HitKind::MasterCombo) {
                    // Consume the activating click so clicking the open dropdown closes it without reopening on release.
                    if (cb_.on_close_master_combo) {
                        cb_.on_close_master_combo(cb_ctx_);
                    }
                    handled = true;
                    result  = MA_ACTIVATEANDEAT;
                    return;
                }
            }
        }
    }
}

void QuickPanel::OnDeviceLostDetected() noexcept {
    if (cb_.on_device_lost) cb_.on_device_lost(cb_ctx_);
}

HCURSOR QuickPanel::ResolveCursor(float x_dip, float y_dip) const noexcept {
    if (win_drag_ == WindowDragKind::ResizeTop || win_drag_ == WindowDragKind::ResizeBottom) {
        return ::LoadCursorW(nullptr, IDC_SIZENS);
    }
    if (reposition_mode_) {
        return ::LoadCursorW(nullptr, IDC_HAND);
    }
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (hit != nullptr) {
        if (hit->kind == HitKind::ResizeGripTop || hit->kind == HitKind::ResizeGripBottom) {
            return ::LoadCursorW(nullptr, IDC_SIZENS);
        }
        if (hit->kind != HitKind::None && hit->kind != HitKind::ScrollbarTrack && hit->kind != HitKind::ClearToast) {
            return ::LoadCursorW(nullptr, IDC_HAND);
        }
    }
    return ::LoadCursorW(nullptr, IDC_ARROW);
}

} // namespace sr::ui
