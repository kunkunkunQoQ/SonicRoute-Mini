#include "views/device_volumes_panel.hpp"
#include "views/device_targets.hpp"

#include "sr_platform/i18n.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sr::ui {

namespace {

constexpr wchar_t   kDeviceVolumesClass[] = L"SonicRouteMini_DeviceVolumesPanel";
constexpr ULONGLONG kDragGuardTimeoutMs   = 450ULL;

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

bool IsLinked(const sr::platform::MiniConfig& cfg, std::wstring_view id) noexcept {
    for (const auto& l : cfg.linked_render_device_ids) {
        if (WideEqCI(l, id)) return true;
    }
    return false;
}

bool IsDeviceRowHitKind(HitKind k) noexcept {
    return k == HitKind::DeviceRow
        || k == HitKind::DeviceSetDefault
        || k == HitKind::DeviceMute
        || k == HitKind::DeviceSlider;
}

std::wstring DisplayLabel(const sr::platform::MiniConfig& cfg, const sr::audio::EndpointInfo& ep) {
    for (const auto& al : cfg.device_aliases) {
        if (WideEqCI(al.id, ep.id) && !al.alias.empty()) return al.alias;
    }
    return ep.friendly_name;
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

} // namespace

void DeviceVolumesPanel::Bind(
    sr::audio::AudioEngine*       engine,
    const DeviceVolumesCallbacks& cb,
    void*                         cb_ctx) noexcept {
    engine_ = engine;
    cb_     = cb;
    cb_ctx_ = cb_ctx;
}

void DeviceVolumesPanel::SyncState(
    sr::audio::SnapshotPtr          snap,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal) noexcept {
    if (RenderTargetsChanged(snap_.Get(), snap.Get()) || cfg_.hidden_device_ids != cfg.hidden_device_ids) {
        hits_.Clear();
        has_pressed_ = false;
        link_press_row_ = -1;
        if (drag_.dragging && (!snap || std::none_of(snap->render_endpoints.begin(), snap->render_endpoints.end(),
            [&](const auto& ep) { return ep.available && WideEqCI(ep.id, drag_.endpoint_id); }))) {
            OnLButtonUp(0, 0, 0);
        }
    }
    snap_ = std::move(snap);
    cfg_  = cfg;
    pal_  = pal;

    // Prune smooth_peaks_ for disconnected endpoints so the 64-entry cap never wedges.
    if (!smooth_peaks_.empty()) {
        if (!snap_) {
            smooth_peaks_.clear();
        } else {
            smooth_peaks_.erase(
                std::remove_if(smooth_peaks_.begin(), smooth_peaks_.end(), [&](const SmoothPeakEntry& entry) {
                    for (const auto& ep : snap_->render_endpoints) {
                        if (ep.available && sr::platform::Fnv1a64WideInsensitive(ep.id) == entry.hash) {
                            return false;
                        }
                    }
                    return true;
                }),
                smooth_peaks_.end());
        }
    }

    InvalidateRender();
}

size_t DeviceVolumesPanel::VisibleDeviceCount() const noexcept {
    if (!snap_) return 0u;
    size_t n = 0;
    size_t avail = 0;
    for (const auto& ep : snap_->render_endpoints) {
        if (!ep.available) continue;
        ++avail;
        if (!IsHidden(cfg_, ep.id)) ++n;
    }
    return (n > 0u) ? n : avail;
}

RECT DeviceVolumesPanel::SolveDockRect(
    RECT            anchor_px,
    float           mon_dpi,
    const RECT*     left_occupied_px,
    DeviceDockSide& out_side,
    bool*           out_needs_clear_left) const noexcept {
    if (out_needs_clear_left != nullptr) {
        *out_needs_clear_left = false;
    }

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

    const size_t vis_count = VisibleDeviceCount();
    const float  nat_h_dip = kHeaderHDip + 12.0f + ((vis_count == 0u) ? 48.0f : static_cast<float>(vis_count) * kRowHDip);
    const int    nat_h_px  = std::max(110, static_cast<int>(std::lround(nat_h_dip * s)));

    // Policy: few visible devices that fit comfortably above QuickPanel -> dock ABOVE with exact auto-fit height.
    const int above_avail_px = static_cast<int>(anchor_px.top) - gap_px - static_cast<int>(work_px.top);
    const bool few_and_fits_above =
        (vis_count <= static_cast<size_t>(kMaxAboveDevices)) &&
        (above_avail_px >= nat_h_px);

    if (few_and_fits_above) {
        out_side = DeviceDockSide::Above;
        const int rx = std::clamp(
            static_cast<int>(anchor_px.left),
            static_cast<int>(work_px.left),
            std::max(static_cast<int>(work_px.left), static_cast<int>(work_px.right) - width_px));
        const int ry = static_cast<int>(anchor_px.top) - gap_px - nat_h_px;
        return RECT{ rx, ry, rx + width_px, ry + nat_h_px };
    }

    // Many devices (or insufficient space above): dock on LEFT of QuickPanel at exact matching height.
    const int rh = std::min(owner_h_px, work_h_px);
    const int ry = std::clamp(
        static_cast<int>(anchor_px.top),
        static_cast<int>(work_px.top),
        std::max(static_cast<int>(work_px.top), static_cast<int>(work_px.bottom) - rh));

    // If MiniSettingsPanel currently occupies an adjacent side slot, check which side it sits on
    // relative to QuickPanel so we never overlap QuickPanel when QuickPanel is at the screen's left edge.
    if (left_occupied_px != nullptr) {
        const bool occupied_is_left = (left_occupied_px->right <= anchor_px.left + gap_px);
        if (occupied_is_left) {
            const int far_left_x = static_cast<int>(left_occupied_px->left) - gap_px - width_px;
            if (far_left_x >= static_cast<int>(work_px.left)) {
                out_side = DeviceDockSide::Left;
                return RECT{ far_left_x, ry, far_left_x + width_px, ry + rh };
            }
        } else {
            // MiniSettingsPanel fell back to the right of QuickPanel: try docking to the right of Settings.
            const int far_right_x = static_cast<int>(left_occupied_px->right) + gap_px;
            if (far_right_x + width_px <= static_cast<int>(work_px.right)) {
                out_side = DeviceDockSide::Right;
                return RECT{ far_right_x, ry, far_right_x + width_px, ry + rh };
            }
        }
        if (out_needs_clear_left != nullptr) {
            *out_needs_clear_left = true;
        }
    }

    const int left_x = static_cast<int>(anchor_px.left) - gap_px - width_px;
    if (left_x >= static_cast<int>(work_px.left)) {
        out_side = DeviceDockSide::Left;
        return RECT{ left_x, ry, left_x + width_px, ry + rh };
    }

    // Fallback when QuickPanel is pinned to the far-left edge of screen: dock Right if space permits
    const int right_x = static_cast<int>(anchor_px.right) + gap_px;
    if (right_x + width_px <= static_cast<int>(work_px.right)) {
        out_side = DeviceDockSide::Right;
        return RECT{ right_x, ry, right_x + width_px, ry + rh };
    }

    // Last-resort clamped Above (scrollable)
    out_side = DeviceDockSide::Above;
    const int clamped_h = std::max(110, std::min(nat_h_px, std::max(110, above_avail_px)));
    const int rx = std::clamp(
        static_cast<int>(anchor_px.left),
        static_cast<int>(work_px.left),
        std::max(static_cast<int>(work_px.left), static_cast<int>(work_px.right) - width_px));
    const int fallback_y = std::max(static_cast<int>(work_px.top), static_cast<int>(anchor_px.top) - gap_px - clamped_h);
    return RECT{ rx, fallback_y, rx + width_px, fallback_y + clamped_h };
}

void DeviceVolumesPanel::ShowDockedTo(
    HINSTANCE                       hinst,
    HWND                            tray_host_hwnd,
    UINT                            dismiss_msg,
    GpuContext&                     gpu,
    const sr::platform::MiniConfig& cfg,
    const ThemePalette&             pal,
    RECT                            quick_panel_screen_px,
    const RECT*                     left_occupied_px,
    bool                            activate,
    bool*                           out_needs_clear_left) noexcept {
    cfg_ = cfg;
    pal_ = pal;

    const auto backdrop_pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
    if (!EnsureCreated(hinst, tray_host_hwnd, dismiss_msg, kDeviceVolumesClass, gpu, pal.dark, backdrop_pref, pal.high_contrast, cfg.background_opacity)) {
        return;
    }

    const float mon_dpi = QueryMonitorDpiForRect(quick_panel_screen_px);
    dpi_ = mon_dpi;
    const RECT rc = SolveDockRect(quick_panel_screen_px, mon_dpi, left_occupied_px, docked_side_, out_needs_clear_left);
    last_frame_qpc_ = QueryQpcNow();
    pal_ = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, backdrop_.backdrop_active, cfg.background_opacity, backdrop_.provides_window_fill);
    const float slide_dx = (docked_side_ == DeviceDockSide::Left) ? 12.0f
                         : ((docked_side_ == DeviceDockSide::Right) ? -12.0f : 0.0f);
    const float slide_dy = (docked_side_ == DeviceDockSide::Above) ? 12.0f : 0.0f;
    ShowAnimated(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, slide_dx, slide_dy, 175.0f, activate);
}

void DeviceVolumesPanel::RepositionDockedTo(
    RECT        quick_panel_screen_px,
    const RECT* left_occupied_px,
    bool*       out_needs_clear_left) noexcept {
    if (!visible_ || hwnd_ == nullptr) return;
    const float mon_dpi = QueryMonitorDpiForRect(quick_panel_screen_px);
    dpi_ = mon_dpi;
    const RECT rc = SolveDockRect(quick_panel_screen_px, mon_dpi, left_occupied_px, docked_side_, out_needs_clear_left);

    const RECT cur = RestingScreenRect();
    if (cur.left == rc.left && cur.top == rc.top && cur.right == rc.right && cur.bottom == rc.bottom) {
        return;
    }
    MoveResize(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
    (void)RenderIfNeeded(true, false);
}

bool DeviceVolumesPanel::CanFitBesideLeft(RECT quick_panel_screen_px, RECT left_occupied_px) const noexcept {
    const float mon_dpi = QueryMonitorDpiForRect(quick_panel_screen_px);
    DeviceDockSide side = DeviceDockSide::Above;
    bool needs_clear_left = false;
    (void)SolveDockRect(quick_panel_screen_px, mon_dpi, &left_occupied_px, side, &needs_clear_left);
    return !needs_clear_left;
}

void DeviceVolumesPanel::ApplyOptimisticEndpoints(
    const std::vector<sr::platform::LinkedWriteAction>& actions,
    uint32_t                                            drag_ver) noexcept {
    const ULONGLONG expire = ::GetTickCount64() + kDragGuardTimeoutMs;
    bool changed = false;
    for (const auto& act : actions) {
        OptimisticEndpoint* slot = nullptr;
        for (auto& existing : optimistic_) {
            if (WideEqCI(existing.endpoint_id, act.id)) {
                slot = &existing;
                break;
            }
        }
        if (slot == nullptr) {
            optimistic_.push_back(OptimisticEndpoint{ act.id, -1.0f, -1, drag_ver, expire });
            slot = &optimistic_.back();
        }
        if (act.target_pct >= 0) {
            slot->scalar = static_cast<float>(std::clamp(act.target_pct, 0, 100)) * 0.01f;
        }
        if (act.mute_op == sr::platform::LinkedMuteOp::Mute) {
            slot->muted = 1;
        } else if (act.mute_op == sr::platform::LinkedMuteOp::Unmute) {
            slot->muted = 0;
        }
        slot->drag_version     = drag_ver;
        slot->guard_until_tick = expire;
        changed = true;
    }
    if (changed) {
        InvalidateRender();
    }
}

void DeviceVolumesPanel::NotifyCommandCompleted(const sr::audio::CommandResult& /*res*/) noexcept {
    // Wait until SnapshotChanged delivers the fresh AudioSnapshot (RetireCompletedOptimistic)
    // so sliders/mute buttons never briefly snap back during the 15ms snapshot coalesce window.
}

void DeviceVolumesPanel::RetireCompletedOptimistic(uint32_t completed_ver) noexcept {
    if (drag_.dragging || optimistic_.empty()) {
        return;
    }
    const ULONGLONG now = ::GetTickCount64();
    const size_t before = optimistic_.size();
    optimistic_.erase(
        std::remove_if(optimistic_.begin(), optimistic_.end(), [&](const OptimisticEndpoint& e) {
            return e.drag_version <= completed_ver || now >= e.guard_until_tick;
        }),
        optimistic_.end());
    if (optimistic_.size() != before) {
        InvalidateRender();
    }
}

bool DeviceVolumesPanel::NeedsAnimation() const noexcept {
    if (!visible_) return false;
    if (PanelWindowBase::NeedsAnimation()) return true;
    if (cfg_.show_peak_meter) {
        if (any_peak_nonzero_) return true;
        if (engine_ && engine_->HasActivePeakSignal()) return true;
    }
    return false;
}

float DeviceVolumesPanel::ReadAndSmoothPeak(uint64_t ep_hash, uint32_t peak_slot, float dt_sec) noexcept {
    float raw = 0.0f;
    if (cfg_.show_peak_meter && engine_ && snap_ && peak_slot < sr::audio::kMaxPeakSlots) {
        raw = engine_->ReadPeak(snap_->generation, peak_slot);
    }
    for (auto& e : smooth_peaks_) {
        if (e.hash == ep_hash) {
            e.level = StepPeakSmooth(e.level, raw, dt_sec);
            if (e.level > 0.005f) any_peak_nonzero_ = true;
            return e.level;
        }
    }
    const float next = StepPeakSmooth(0.0f, raw, dt_sec);
    if (smooth_peaks_.size() < 64) smooth_peaks_.push_back(SmoothPeakEntry{ ep_hash, next });
    if (next > 0.005f) any_peak_nonzero_ = true;
    return next;
}

float DeviceVolumesPanel::EffectiveEndpointVol(const sr::audio::EndpointInfo& ep) const noexcept {
    const ULONGLONG now = ::GetTickCount64();
    for (const auto& opt : optimistic_) {
        if (opt.scalar >= 0.0f && (drag_.dragging || now < opt.guard_until_tick) &&
            WideEqCI(opt.endpoint_id, ep.id)) {
            return opt.scalar;
        }
    }
    return ep.volume_scalar;
}

bool DeviceVolumesPanel::EffectiveEndpointMuted(const sr::audio::EndpointInfo& ep) const noexcept {
    const ULONGLONG now = ::GetTickCount64();
    for (const auto& opt : optimistic_) {
        if (opt.muted >= 0 && (drag_.dragging || now < opt.guard_until_tick) &&
            WideEqCI(opt.endpoint_id, ep.id)) {
            return opt.muted != 0;
        }
    }
    return ep.muted;
}

void DeviceVolumesPanel::OnRender(PanelSurface& surf, GpuContext& gpu) noexcept {
    using sr::platform::StrId;
    using sr::platform::Tr;

    hits_.Clear();
    hits_.Reserve(64);
    row_device_ids_.clear();

    const float dt_sec = StepFrameDeltaSec(last_frame_qpc_);
    any_peak_nonzero_  = false;

    const float w      = WidthDip();
    const float h      = HeightDip();
    const float radius = backdrop_.rounded_by_dwm ? 0.0f : 12.0f;

    DrawRoundedSurface(surf, RectF{ 0.0f, 0.0f, w, h }, radius, pal_.window_bg, pal_.border, 1.0f);

    std::vector<const sr::audio::EndpointInfo*> list;
    size_t active_linked_count = 0;
    if (snap_) {
        for (const auto& ep : snap_->render_endpoints) {
            if (ep.available && !IsHidden(cfg_, ep.id)) {
                list.push_back(&ep);
            }
        }
        // Match QuickPanel & ComboPopupWindow: fall back to all available endpoints if every device is hidden.
        if (list.empty()) {
            for (const auto& ep : snap_->render_endpoints) {
                if (ep.available) list.push_back(&ep);
            }
        }
        for (const auto* ep : list) {
            if (IsLinked(cfg_, ep->id)) {
                ++active_linked_count;
            }
        }
    }

    const float pad_x = 14.0f;

    // Pure clean header bar (no tab switcher): Speaker icon + "设备音量" + count badge + link badge/hint + Close X
    {
        const RectF close_rc{ w - pad_x - 24.0f, 6.0f, 24.0f, 24.0f };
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
            12.0f);

        DrawVectorIcon(
            surf,
            gpu,
            RectF{ pad_x, 10.5f, 15.0f, 15.0f },
            IconGlyph::Speaker,
            pal_.accent,
            1.8f);

        const std::wstring_view title = Tr(StrId::TabDeviceVolumes);
        const float title_w = std::min(close_rc.x - (pad_x + 22.0f) - 46.0f,
                                       std::ceil(MeasureTextWidthDip(gpu, title, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 4.0f);
        const RectF title_rc{ pad_x + 22.0f, 6.0f, std::max(40.0f, title_w), 24.0f };
        DrawTextEllipsis(surf, gpu, title_rc, title, pal_.text_primary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);

        float after_title_x = title_rc.Right();
        if (!list.empty()) {
            wchar_t cnt[16]{};
            ::swprintf_s(cnt, L"%u", static_cast<unsigned>(list.size()));
            const float cw = std::max(22.0f, std::ceil(MeasureTextWidthDip(gpu, cnt, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 12.0f);
            if (title_rc.Right() + 6.0f + cw < close_rc.x - 6.0f) {
                const RectF crc{ title_rc.Right() + 6.0f, 9.5f, cw, 17.0f };
                DrawBadge(surf, gpu, pal_, crc, cnt, pal_.nav_selected, pal_.dark ? pal_.text_primary : pal_.accent, 10.0f);
                after_title_x = crc.Right();
            }
        }

        // Right-aligned linked status pill (>= 2 linked) or subtle Ctrl+click hint (when >= 2 visible devices)
        const float hint_avail = close_rc.x - 6.0f - (after_title_x + 8.0f);
        if (list.size() >= 2u && hint_avail >= 48.0f) {
            if (active_linked_count >= 2u) {
                wchar_t lbuf[32]{};
                (void)sr::platform::FormatStr(lbuf, std::size(lbuf), StrId::DeviceLinkedCountFormat, static_cast<unsigned>(active_linked_count));
                const float lw = std::min(hint_avail, std::ceil(MeasureTextWidthDip(gpu, lbuf, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 14.0f);
                const RectF lrc{ close_rc.x - 6.0f - lw, 9.5f, lw, 17.0f };
                DrawBadge(surf, gpu, pal_, lrc, lbuf, pal_.nav_selected, pal_.dark ? pal_.text_primary : pal_.accent, 10.0f);
            } else {
                const std::wstring_view htxt = Tr(active_linked_count == 1u ? StrId::DeviceLinkPickMore : StrId::DeviceLinkHint);
                const UiColor hcol = (active_linked_count == 1u)
                    ? (pal_.dark ? pal_.text_primary : pal_.accent)
                    : pal_.text_secondary.WithAlphaFraction(0.75f);
                DrawTextEllipsis(
                    surf,
                    gpu,
                    RectF{ after_title_x + 8.0f, 8.0f, hint_avail, 20.0f },
                    htxt,
                    hcol,
                    10.0f,
                    DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }

        DrawRoundedSurface(surf, RectF{ pad_x, kHeaderHDip - 1.0f, w - pad_x * 2.0f, 1.0f }, 0.0f, pal_.border.WithAlphaFraction(0.7f));
    }

    viewport_rc_ = RectF{ pad_x, kHeaderHDip + 6.0f, w - pad_x * 2.0f, std::max(32.0f, h - kHeaderHDip - 12.0f) };
    content_h_   = static_cast<float>(list.size()) * kRowHDip;
    scroll_y_    = std::clamp(scroll_y_, 0.0f, std::max(0.0f, content_h_ - viewport_rc_.h));

    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx) return;

    if (list.empty()) {
        DrawTextEllipsis(surf, gpu, viewport_rc_, Tr(StrId::NoDevicesAvailable), pal_.text_secondary, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }

    const bool  need_sb = (content_h_ > viewport_rc_.h + 0.5f);
    // Scrollbar sits in the right outer margin so device rows keep full width
    const float row_w   = viewport_rc_.w;
    const std::wstring_view def_badge = Tr(StrId::CurrentDefaultBadge);
    const float badge_w = std::clamp(std::ceil(MeasureTextWidthDip(gpu, def_badge, 10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD)) + 14.0f, 40.0f, row_w * 0.42f);

    ctx->PushAxisAlignedClip(viewport_rc_.ToD2D(), D2D1_ANTIALIAS_MODE_ALIASED);
    hits_.PushClip(viewport_rc_);

    for (size_t i = 0; i < list.size(); ++i) {
        const auto& ep = *list[i];
        const uint32_t row_id = static_cast<uint32_t>(row_device_ids_.size());
        row_device_ids_.push_back(ep.id);

        const float ep_peak = ReadAndSmoothPeak(ep.endpoint_hash, ep.peak_slot, dt_sec);
        const float ry = viewport_rc_.y + static_cast<float>(i) * kRowHDip - scroll_y_;
        if (ry + kRowHDip < viewport_rc_.y || ry > viewport_rc_.Bottom()) continue;

        const bool is_def    = ep.is_default_multimedia || ep.is_default_console;
        const bool is_linked = IsLinked(cfg_, ep.id);

        // Full-row background hit region so Ctrl+Click anywhere on the row toggles link (matches mainline ov.row:)
        hits_.Add(RectF{ viewport_rc_.x, ry, row_w, kRowHDip - 3.0f }, HitKind::DeviceRow, row_id);

        // Top line (20 DIP): status dot / linked ring (exact OutputVolumesPopupWindow.cs parity) + clickable name + Default badge
        const RectF name_row{ viewport_rc_.x, ry, row_w, 20.0f };
        hits_.Add(name_row, HitKind::DeviceSetDefault, row_id);
        const bool name_hov = has_hover_ && hover_item_.kind == HitKind::DeviceSetDefault && hover_item_.id == row_id;
        const bool name_prs = has_pressed_ && pressed_item_.kind == HitKind::DeviceSetDefault && pressed_item_.id == row_id;

        const float dot_cx = name_row.x + 6.0f;
        const float dot_cy = name_row.CenterY();
        if (!is_linked || is_def) {
            const float dot_r = is_linked ? 3.0f : 3.5f;
            if (auto* b = surf.SolidBrush(ToD2DColor(is_def ? pal_.accent : pal_.text_secondary.WithAlphaFraction(0.55f)))) {
                ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dot_cx, dot_cy), dot_r, dot_r), b);
            }
        }
        if (is_linked) {
            if (auto* b = surf.SolidBrush(ToD2DColor(pal_.accent))) {
                ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dot_cx, dot_cy), 5.0f, 5.0f), b, 1.35f);
            }
        }

        const UiColor name_ink = name_prs ? pal_.accent_pressed : (name_hov ? pal_.accent : pal_.text_primary);
        if (is_def) {
            DrawTextEllipsis(
                surf,
                gpu,
                RectF{ name_row.x + 15.0f, name_row.y, std::max(10.0f, row_w - badge_w - 21.0f), name_row.h },
                DisplayLabel(cfg_, ep),
                name_ink,
                12.0f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD);
            const RectF badge_rc{ name_row.Right() - badge_w, name_row.CenterY() - 8.5f, badge_w, 17.0f };
            DrawBadge(surf, gpu, pal_, badge_rc, def_badge, pal_.nav_selected, pal_.dark ? pal_.text_primary : pal_.accent, 10.0f);
        } else {
            DrawTextEllipsis(
                surf,
                gpu,
                RectF{ name_row.x + 15.0f, name_row.y, std::max(10.0f, row_w - 15.0f), name_row.h },
                DisplayLabel(cfg_, ep),
                name_ink,
                12.0f,
                DWRITE_FONT_WEIGHT_NORMAL);
        }

        // Control line (ry + 22): 50x26 Secondary mute button + Compact volume slider + 42 DIP "%"
        const float ctrl_y = ry + 22.0f;
        const RectF mute_rc{ viewport_rc_.x, ctrl_y + 1.0f, 50.0f, 26.0f };
        const RectF pct_rc{ viewport_rc_.x + row_w - 42.0f, ctrl_y, 42.0f, 28.0f };
        const RectF sl_rc{ mute_rc.Right() + 6.0f, ctrl_y, std::max(40.0f, pct_rc.x - 6.0f - (mute_rc.Right() + 6.0f)), 28.0f };

        hits_.Add(mute_rc, HitKind::DeviceMute, row_id);
        hits_.Add(sl_rc, HitKind::DeviceSlider, row_id);

        const bool muted = EffectiveEndpointMuted(ep);
        DrawSecondaryButton(
            surf,
            gpu,
            pal_,
            mute_rc,
            L"",
            muted ? IconGlyph::SpeakerMuted : IconGlyph::Speaker,
            muted,
            has_hover_ && hover_item_.kind == HitKind::DeviceMute && hover_item_.id == row_id,
            has_pressed_ && pressed_item_.kind == HitKind::DeviceMute && pressed_item_.id == row_id,
            false,
            true,
            6.0f);

        const float vol = EffectiveEndpointVol(ep);
        DrawVolumeSlider(
            surf,
            pal_,
            sl_rc,
            vol,
            ep_peak,
            muted,
            cfg_.show_peak_meter,
            has_hover_ && hover_item_.kind == HitKind::DeviceSlider && hover_item_.id == row_id,
            drag_.dragging && WideEqCI(drag_.endpoint_id, ep.id),
            true,
            true);

        wchar_t pct[16]{};
        ::swprintf_s(pct, L"%d%%", static_cast<int>(std::lround(vol * 100.0f)));
        DrawTextEllipsis(surf, gpu, pct_rc, pct, pal_.text_primary, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false);
    }

    hits_.PopClip();
    ctx->PopAxisAlignedClip();

    if (need_sb) {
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
}

void DeviceVolumesPanel::DispatchSliderDrag(float x_dip) noexcept {
    const float val = VolumeSliderValueFromX(drag_.slider_rect, x_dip, true);
    const uint32_t ver = next_drag_ver_++;

    if (cb_.on_set_endpoint_volume && !drag_.endpoint_id.empty()) {
        cb_.on_set_endpoint_volume(cb_ctx_, drag_.endpoint_id.c_str(), sr::audio::DataFlow::Render, val, sr::audio::MuteOp::Unchanged, ver);
    }
    InvalidateRender();
}

void DeviceVolumesPanel::OnPointerMove(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    if (drag_.dragging) {
        DispatchSliderDrag(x_dip);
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

void DeviceVolumesPanel::OnPointerLeave() noexcept {
    if (has_hover_) {
        has_hover_ = false;
        InvalidateRender();
    }
}

void DeviceVolumesPanel::OnHidePanel() noexcept {
    link_press_row_ = -1;
    has_pressed_    = false;
    has_hover_      = false;
    scrollbar_drag_ = false;
    last_frame_qpc_ = 0;
    if (drag_.dragging) {
        drag_.dragging = false;
        if (cb_.on_end_endpoint_drag) {
            cb_.on_end_endpoint_drag(cb_ctx_);
        }
    }
}

void DeviceVolumesPanel::OnLButtonDown(float x_dip, float y_dip, WPARAM keys) noexcept {
    link_press_row_ = -1;
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (!hit) return;

    const bool ctrl_down = ((keys & MK_CONTROL) != 0) || ((::GetKeyState(VK_CONTROL) & 0x8000) != 0);
    if (ctrl_down && IsDeviceRowHitKind(hit->kind) && hit->id < row_device_ids_.size()) {
        // Verbatim mainline OutputVolumesPopupWindow.OnPointerDown: Ctrl+Click anywhere on a row toggles volume link
        link_press_row_ = static_cast<int32_t>(hit->id);
        has_pressed_    = false;
        ::SetCapture(hwnd_);
        return;
    }

    pressed_item_ = *hit;
    has_pressed_  = true;

    if (hit->kind == HitKind::ScrollbarTrack) {
        scrollbar_drag_ = true;
        ::SetCapture(hwnd_);
        OnPointerMove(x_dip, y_dip, 0);
        return;
    }

    if (hit->kind == HitKind::DeviceSlider && hit->id < row_device_ids_.size()) {
        drag_.dragging    = true;
        drag_.endpoint_id = row_device_ids_[hit->id];
        drag_.slider_rect = hit->rect;
        if (cb_.on_begin_endpoint_drag) {
            cb_.on_begin_endpoint_drag(cb_ctx_);
        }
        ::SetCapture(hwnd_);
        DispatchSliderDrag(x_dip);
        return;
    }
    InvalidateRender();
}

void DeviceVolumesPanel::OnCaptureLost() noexcept {
    link_press_row_ = -1;
    has_pressed_ = false;
    if (drag_.dragging || scrollbar_drag_) OnLButtonUp(0, 0, 0);
}

void DeviceVolumesPanel::OnLButtonUp(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    if (link_press_row_ >= 0) {
        const int32_t pressed_row = link_press_row_;
        link_press_row_ = -1;
        has_pressed_    = false;
        if (::GetCapture() == hwnd_) ::ReleaseCapture();
        const HitItem* hit = hits_.HitTest(x_dip, y_dip);
        if (hit && IsDeviceRowHitKind(hit->kind) &&
            static_cast<int32_t>(hit->id) == pressed_row &&
            static_cast<size_t>(pressed_row) < row_device_ids_.size() &&
            cb_.on_toggle_device_link) {
            cb_.on_toggle_device_link(cb_ctx_, row_device_ids_[static_cast<size_t>(pressed_row)].c_str());
        }
        InvalidateRender();
        return;
    }

    if (drag_.dragging) {
        drag_.dragging = false;
        has_pressed_   = false;
        if (::GetCapture() == hwnd_) ::ReleaseCapture();
        if (cb_.on_end_endpoint_drag) {
            cb_.on_end_endpoint_drag(cb_ctx_);
        }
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

    switch (hit->kind) {
    case HitKind::HeaderClose:
        if (cb_.on_close_requested) cb_.on_close_requested(cb_ctx_);
        break;
    case HitKind::DeviceSetDefault:
        if (hit->id < row_device_ids_.size() && cb_.on_set_default_device) {
            cb_.on_set_default_device(cb_ctx_, row_device_ids_[hit->id].c_str(), sr::audio::DataFlow::Render, true);
        }
        break;
    case HitKind::DeviceMute:
        if (hit->id < row_device_ids_.size() && cb_.on_set_endpoint_volume) {
            cb_.on_set_endpoint_volume(cb_ctx_, row_device_ids_[hit->id].c_str(), sr::audio::DataFlow::Render, -1.0f, sr::audio::MuteOp::Toggle, 0);
        }
        break;
    default:
        break;
    }
}

void DeviceVolumesPanel::OnRButtonUp(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    if (!snap_ || !cb_.on_open_volume_preset) return;
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (!hit) return;

    if ((hit->kind == HitKind::DeviceSlider || hit->kind == HitKind::DeviceMute || hit->kind == HitKind::DeviceSetDefault) &&
        hit->id < row_device_ids_.size()) {
        const std::wstring& id = row_device_ids_[hit->id];
        for (const auto& ep : snap_->render_endpoints) {
            if (WideEqCI(ep.id, id)) {
                POINT pt{ DipToPx(x_dip), DipToPx(y_dip) };
                ::ClientToScreen(hwnd_, &pt);
                cb_.on_open_volume_preset(cb_ctx_, pt, ep.id.c_str(), sr::audio::DataFlow::Render, EffectiveEndpointVol(ep), EffectiveEndpointMuted(ep));
                break;
            }
        }
    }
}

void DeviceVolumesPanel::OnMouseWheel(float x_dip, float y_dip, int delta, WPARAM /*keys*/) noexcept {
    if (snap_ && cb_.on_set_endpoint_volume) {
        const HitItem* hit = hits_.HitTest(x_dip, y_dip);
        if (hit && hit->kind == HitKind::DeviceSlider && hit->id < row_device_ids_.size()) {
            const std::wstring& id = row_device_ids_[hit->id];
            for (const auto& ep : snap_->render_endpoints) {
                if (WideEqCI(ep.id, id)) {
                    const float step = static_cast<float>(std::clamp(cfg_.volume_step, 1, 20)) * 0.01f * ((delta > 0) ? 1.0f : -1.0f);
                    const float next = std::clamp(EffectiveEndpointVol(ep) + step, 0.0f, 1.0f);
                    cb_.on_set_endpoint_volume(cb_ctx_, ep.id.c_str(), sr::audio::DataFlow::Render, next, sr::audio::MuteOp::Unchanged, next_drag_ver_++);
                    return;
                }
            }
        }
    }

    const float max_s = std::max(0.0f, content_h_ - viewport_rc_.h);
    if (max_s <= 0.0f) return;
    scroll_y_ = std::clamp(scroll_y_ - (static_cast<float>(delta) / 120.0f) * 48.0f, 0.0f, max_s);
    InvalidateRender();
}

void DeviceVolumesPanel::OnEscapePressed() noexcept {
    if (cb_.on_close_requested) cb_.on_close_requested(cb_ctx_);
}

void DeviceVolumesPanel::OnDeviceLostDetected() noexcept {
    if (cb_.on_device_lost) cb_.on_device_lost(cb_ctx_);
}

HCURSOR DeviceVolumesPanel::ResolveCursor(float x_dip, float y_dip) const noexcept {
    const HitItem* hit = hits_.HitTest(x_dip, y_dip);
    if (hit && hit->kind != HitKind::None && hit->kind != HitKind::ScrollbarTrack) {
        if (hit->kind == HitKind::DeviceRow) {
            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            return ::LoadCursorW(nullptr, ctrl ? IDC_HAND : IDC_ARROW);
        }
        return ::LoadCursorW(nullptr, IDC_HAND);
    }
    return ::LoadCursorW(nullptr, IDC_ARROW);
}

} // namespace sr::ui
