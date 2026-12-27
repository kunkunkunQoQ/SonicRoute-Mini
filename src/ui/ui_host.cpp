#include "sr_ui/ui_host.hpp"

#include "gfx/backdrop_dwm.hpp"
#include "gfx/gpu_context.hpp"
#include "gfx/gpu_lifecycle.hpp"
#include "gfx/icon_atlas.hpp"
#include "shell/tray_host_window.hpp"
#include "shell/tray_native_menu.hpp"
#include "sr_audio/engine.hpp"
#include "sr_platform/app_paths.hpp"
#include "sr_platform/autostart.hpp"
#include "sr_platform/config_store.hpp"
#include "sr_platform/i18n.hpp"
#include "sr_platform/mini_json.hpp"
#include "sr_platform/ring_log.hpp"
#include "sr_platform/volume_link.hpp"
#include "sr_platform/win_raii.hpp"
#include "views/device_volumes_panel.hpp"
#include "views/mini_settings_panel.hpp"
#include "views/popup_overlays.hpp"
#include "views/quick_panel.hpp"
#include "views/theme_tokens.hpp"

#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#ifndef SR_MINI_VERSION_STRING
#define SR_MINI_VERSION_STRING "1.01"
#endif

namespace sr::ui {

namespace {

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

bool IsHiddenDevice(const sr::platform::MiniConfig& cfg, std::wstring_view id) noexcept {
    for (const auto& h : cfg.hidden_device_ids) {
        if (WideEqCI(h, id)) return true;
    }
    return false;
}

std::wstring EndpointLabel(const sr::platform::MiniConfig& cfg, const sr::audio::EndpointInfo& ep) {
    for (const auto& al : cfg.device_aliases) {
        if (WideEqCI(al.id, ep.id) && !al.alias.empty()) return al.alias;
    }
    return ep.friendly_name;
}

} // namespace

struct UiHost::Impl {
    HINSTANCE                  hinst       = nullptr;
    sr::audio::AudioEngine*    engine      = nullptr;
    sr::platform::ConfigStore* config      = nullptr;
    sr::platform::AppPaths     paths_{};
    bool                       initialized = false;

    std::atomic<HWND>          atomic_host_hwnd{ nullptr };
    std::atomic<uint32_t>      pending_audio_events{ 0u };
    sr::platform::SrwLock      cmd_res_lock;
    std::vector<sr::audio::CommandResult> pending_cmd_results;

    TrayHostWindow             tray_host;
    QuickPanel                 quick_panel;
    DeviceVolumesPanel         device_panel;
    MiniSettingsPanel          settings_panel;
    ComboPopupWindow           combo_popup;
    VolumePresetPopupWindow    preset_popup;

    // Context for active volume preset right-click popup
    struct PresetTarget {
        bool                is_endpoint     = false;
        bool                from_device_pnl = false;
        sr::audio::DataFlow flow            = sr::audio::DataFlow::Render;
        uint32_t            pid             = 0;
        std::wstring        endpoint_id;
    } preset_target_{};

    // Hold the original process object across device changes. A missing audio
    // session alone is not an exit (the app may just be switching outputs).
    struct MirrorSource {
        sr::platform::UniqueHandle process;
        HANDLE wait = nullptr;
        ~MirrorSource() {
            if (wait) ::UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
        }
        static void CALLBACK Exited(void* context, BOOLEAN) noexcept {
            auto* host = static_cast<Impl*>(context);
            const auto bit = static_cast<uint32_t>(sr::audio::EventMask::MirrorState);
            if (!host->pending_audio_events.fetch_or(bit)) {
                if (const HWND hwnd = host->atomic_host_hwnd.load()) ::PostMessageW(hwnd, WM_APP_AUDIO_EVENT, 0, 0);
            }
        }
    };
    struct ActiveUiMirror {
        uint32_t     pid       = 0;
        std::wstring endpoint_id;
        uint64_t     mirror_id = 0;
        std::shared_ptr<MirrorSource> source;
    };

    std::vector<ActiveUiMirror> ui_mirrors_;
    struct PendingPrimary {
        uint64_t     cmd_id;
        uint32_t     pid;
        std::wstring endpoint_id;
    };
    std::vector<PendingPrimary> pending_primaries_;

    struct PendingEndpointWrite {
        std::wstring id;
        int          vol_pct     = -1;
        int8_t       muted       = -1;
        uint32_t     drag_ver    = 0;
        ULONGLONG    expire_tick = 0;
    };
    sr::platform::LinkedVolumePlanner linked_vol_planner_;
    std::vector<PendingEndpointWrite> pending_ep_writes_;
    uint32_t                          next_linked_ver_    = 50000u;
    uint32_t                          last_done_ep_ver_   = 0u;

    POINT                      last_tray_click_pt{};
    ULONGLONG                  last_dismiss_tick_   = 0;
    uint32_t                   last_external_fg_pid = 0;
    bool                       last_any_visible     = false;
    bool                       tray_menu_open_      = false;
    bool                       restore_device_after_reposition = false;

    void StopAllMirrors() noexcept {
        if (!engine) {
            ui_mirrors_.clear();
            return;
        }
        for (const auto& m : ui_mirrors_) {
            engine->StopMirror(m.mirror_id);
        }
        ui_mirrors_.clear();
    }

    void RetireExitedMirrors() noexcept {
        std::erase_if(ui_mirrors_, [&](const ActiveUiMirror& m) {
            if (!m.source->process || ::WaitForSingleObject(m.source->process.Get(), 0) != WAIT_OBJECT_0) return false;
            engine->StopMirror(m.mirror_id);
            return true;
        });
    }

    void StopMirrorFor(uint32_t pid, std::wstring_view ep_id) noexcept {
        if (!engine || pid == 0u || ep_id.empty()) return;
        for (auto it = ui_mirrors_.begin(); it != ui_mirrors_.end(); ) {
            if (it->pid == pid && WideEqCI(it->endpoint_id, ep_id)) {
                engine->StopMirror(it->mirror_id);
                it = ui_mirrors_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void ToggleAppMirror(uint32_t pid, const wchar_t* ep_id) noexcept {
        if (!engine || pid == 0u || !ep_id || !*ep_id) return;

        RetireExitedMirrors();
        std::shared_ptr<MirrorSource> source;
        std::wstring target(ep_id);
        for (auto it = ui_mirrors_.begin(); it != ui_mirrors_.end(); ++it) {
            if (it->pid == pid) source = it->source;
            if (it->pid == pid && WideEqCI(it->endpoint_id, target)) {
                engine->StopMirror(it->mirror_id);
                ui_mirrors_.erase(it);
                return;
            }
        }

        if (!source) {
            source = std::make_shared<MirrorSource>();
            source->process.Reset(::OpenProcess(SYNCHRONIZE, FALSE, pid));
            if (source->process) {
                if (::WaitForSingleObject(source->process.Get(), 0) != WAIT_TIMEOUT) return;
                (void)::RegisterWaitForSingleObject(&source->wait, source->process.Get(),
                    &MirrorSource::Exited, this, INFINITE, WT_EXECUTEONLYONCE);
            } else if (::GetLastError() != ERROR_ACCESS_DENIED) {
                return;
            }
        }
        sr::audio::MirrorSpec spec{};
        spec.target_pid       = pid;
        spec.include_tree     = true;
        spec.target_device_id = target;
        spec.gain             = 1.0f;
        spec.muted            = false;
        spec.avoid_native_output = true;

        uint64_t mirror_id = 0;
        const sr::audio::Status st = engine->StartMirror(spec, mirror_id);
        if (st == sr::audio::Status::Ok && mirror_id != 0u) {
            ui_mirrors_.push_back(ActiveUiMirror{ pid, std::move(target), mirror_id, std::move(source) });
        } else {
            ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrRouteFailed)), true);
        }
    }

    // ==================== Foreground Tracking (Zero Background Polling) ====================
    void CaptureExternalForegroundPid() noexcept {
        HWND fg = ::GetForegroundWindow();
        if (fg == nullptr) return;
        DWORD pid = 0;
        ::GetWindowThreadProcessId(fg, &pid);
        if (pid != 0u && pid != ::GetCurrentProcessId()) {
            last_external_fg_pid = pid;
            if (engine) {
                (void)engine->SetForegroundPid(pid);
            }
        }
    }

    // ==================== Tray Icon & Tooltip Sync (Cold-Start Safe) ====================
    void SyncTrayVisualsFromSnapshot(const sr::audio::AudioSnapshot* snap) noexcept {
        using sr::platform::StrId;
        const auto cfg = config ? config->Snapshot() : sr::platform::MiniConfig{};

        if (snap == nullptr || snap->render_endpoints.empty()) {
            tray_host.UpdateTrayIcon(false, false);
            tray_host.UpdateTooltip(sr::platform::Tr(StrId::AppName));
            return;
        }

        const sr::audio::EndpointInfo* def_ep = nullptr;
        for (const auto& ep : snap->render_endpoints) {
            if (WideEqCI(ep.id, snap->default_render_id)) {
                def_ep = &ep;
                break;
            }
        }
        if (!def_ep) def_ep = &snap->render_endpoints[0];

        tray_host.UpdateTrayIcon(def_ep->muted, false);

        const std::wstring name = EndpointLabel(cfg, *def_ep);
        wchar_t tip[128]{};
        if (def_ep->muted) {
            (void)sr::platform::FormatStr(tip, std::size(tip), StrId::TrayTooltipMutedFormat, name.c_str());
        } else {
            const int pct = static_cast<int>(std::lround(def_ep->volume_scalar * 100.0f));
            (void)sr::platform::FormatStr(tip, std::size(tip), StrId::TrayTooltipFormat, name.c_str(), pct);
        }
        tray_host.UpdateTooltip(tip);
    }

    void SyncHotkey(const sr::platform::MiniConfig& cfg) noexcept {
        if (!tray_host.UpdateGlobalHotkey(cfg.hotkey_mods, cfg.hotkey_vk) && cfg.hotkey_vk != 0u) {
            ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrHotkeyConflict)), true);
        }
    }

    // ==================== Panel Visibility & GPU Lifecycle ====================
    [[nodiscard]] bool AnyPanelVisible() const noexcept {
        return quick_panel.IsVisible()
            || device_panel.IsVisible()
            || settings_panel.IsVisible()
            || combo_popup.IsVisible()
            || preset_popup.IsVisible();
    }

    [[nodiscard]] bool IsWindowInActivationGroup(HWND hwnd) const noexcept {
        if (hwnd == nullptr) return false;
        HWND root = ::GetAncestor(hwnd, GA_ROOT);
        if (root == nullptr) root = hwnd;
        return root == quick_panel.Hwnd()
            || root == device_panel.Hwnd()
            || root == settings_panel.Hwnd()
            || root == combo_popup.Hwnd()
            || root == preset_popup.Hwnd()
            || root == settings_panel.InlineEditHostHwnd()
            || hwnd == settings_panel.InlineEditHwnd();
    }

    void SyncQuickPanelStateOnly() noexcept {
        if (!quick_panel.IsVisible()) return;
        const auto cfg  = config->Snapshot();
        const auto snap = engine->LatestSnapshot();
        const ThemePalette quick_pal = BuildThemePalette(
            cfg.theme_mode, cfg.accent_preset,
            quick_panel.Backdrop().backdrop_active, cfg.background_opacity,
            quick_panel.Backdrop().provides_window_fill);
        quick_panel.SyncState(
            snap, cfg, quick_pal, tray_host.GpuLifecycle().Icons(),
            device_panel.IsVisible(), settings_panel.IsVisible(), combo_popup.IsVisible());
    }

    void SetDevicePanelPreference(bool open) noexcept {
        if (!config) return;
        if (config->Snapshot().device_panel_open != open) {
            config->Modify([open](sr::platform::MiniConfig& m) {
                m.device_panel_open = open;
            });
        }
    }

    void RepositionDevicePanel() noexcept {
        if (!device_panel.IsVisible() || !quick_panel.IsVisible() || quick_panel.Hwnd() == nullptr) {
            return;
        }
        const RECT qrc = quick_panel.RestingScreenRect();
        RECT src{};
        const RECT* left_occ = nullptr;
        if (settings_panel.IsVisible() && settings_panel.Hwnd() != nullptr) {
            src = settings_panel.RestingScreenRect();
            left_occ = &src;
        }
        bool needs_clear_left = false;
        device_panel.RepositionDockedTo(qrc, left_occ, &needs_clear_left);
        if (needs_clear_left && settings_panel.IsVisible()) {
            settings_panel.CancelInlineEdit();
            settings_panel.HidePanel();
            SyncQuickPanelStateOnly();
        }
    }

    void RepositionCompanions() noexcept {
        if (!quick_panel.IsVisible() || quick_panel.Hwnd() == nullptr) {
            return;
        }
        const RECT qrc = quick_panel.RestingScreenRect();
        if (settings_panel.IsVisible()) {
            settings_panel.RepositionDockedLeftOf(qrc);
        }
        if (device_panel.IsVisible()) {
            RepositionDevicePanel();
        }
        if (restore_device_after_reposition && !quick_panel.IsRepositionMode()) {
            restore_device_after_reposition = false;
            if (config && config->Snapshot().device_panel_open && !device_panel.IsVisible()) {
                OpenDevicePanel(false, false);
            }
        }
    }

    void PushStateToPanels(bool reapply_backdrop = false) noexcept {
        if (!AnyPanelVisible() && tray_host.GpuLifecycle().State() == GpuState::Dormant) {
            return;
        }
        const auto cfg  = config->Snapshot();
        const auto snap = engine->LatestSnapshot();
        const auto pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
        const bool dark = ResolveDarkMode(cfg.theme_mode);
        const bool hc   = IsHighContrast();

        if (reapply_backdrop) {
            quick_panel.ApplyThemeBackdrop(dark, pref, hc, cfg.background_opacity);
            device_panel.ApplyThemeBackdrop(dark, pref, hc, cfg.background_opacity);
            settings_panel.ApplyThemeBackdrop(dark, pref, hc, cfg.background_opacity);
            // Popups always remain crisp solid cards (never blurred/transparent)
            combo_popup.ApplyThemeBackdrop(dark, BackdropPreference::Solid, hc, 100);
            preset_popup.ApplyThemeBackdrop(dark, BackdropPreference::Solid, hc, 100);
        }

        const ThemePalette quick_pal = BuildThemePalette(
            cfg.theme_mode, cfg.accent_preset,
            quick_panel.Backdrop().backdrop_active, cfg.background_opacity,
            quick_panel.Backdrop().provides_window_fill);
        const ThemePalette device_pal = BuildThemePalette(
            cfg.theme_mode, cfg.accent_preset,
            device_panel.Backdrop().backdrop_active, cfg.background_opacity,
            device_panel.Backdrop().provides_window_fill);
        const ThemePalette settings_pal = BuildThemePalette(
            cfg.theme_mode, cfg.accent_preset,
            settings_panel.Backdrop().backdrop_active, cfg.background_opacity,
            settings_panel.Backdrop().provides_window_fill);
        const ThemePalette popup_pal = BuildThemePalette(
            cfg.theme_mode, cfg.accent_preset, false, 100, false);

        quick_panel.SyncState(
            snap, cfg, quick_pal, tray_host.GpuLifecycle().Icons(),
            device_panel.IsVisible(), settings_panel.IsVisible(), combo_popup.IsVisible());
        device_panel.SyncState(snap, cfg, device_pal);
        settings_panel.SyncState(snap, cfg, settings_pal);
        combo_popup.SetPalette(popup_pal);
        preset_popup.SetPalette(popup_pal);

        // Device count or hidden-device list may have changed -> live re-solve Above vs Left dock
        if (device_panel.IsVisible() && quick_panel.IsVisible()) {
            RepositionDevicePanel();
        }
    }

    void ShowToast(std::wstring text, bool is_error) noexcept {
        if (quick_panel.IsVisible()) {
            quick_panel.SetToast(std::move(text), is_error);
            tray_host.ArmOneShotTimer(kTimerStatusToast, 4000u);
        }
    }

    void OpenQuickPanel(bool activate = true) noexcept {
        CaptureExternalForegroundPid();
        if (!tray_host.GpuLifecycle().EnsureWarm()) {
            return;
        }

        auto* gpu = tray_host.GpuLifecycle().Gpu();
        if (!gpu) return;

        const auto cfg  = config->Snapshot();
        const auto snap = engine->LatestSnapshot();
        const ThemePalette pal = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, false, cfg.background_opacity);

        RECT tray_rc{};
        const bool has_tray_rc = tray_host.GetTrayIconRect(tray_rc);
        const bool want_device_open = device_panel.IsVisible() || (cfg.device_panel_open && !quick_panel.IsRepositionMode());

        quick_panel.SyncState(
            snap, cfg, pal, tray_host.GpuLifecycle().Icons(),
            want_device_open, settings_panel.IsVisible(), combo_popup.IsVisible());
        quick_panel.ShowAnchored(
            hinst,
            tray_host.Hwnd(),
            WM_APP_CHECK_DISMISS,
            *gpu,
            tray_host.GpuLifecycle().Icons(),
            cfg,
            pal,
            last_tray_click_pt,
            has_tray_rc,
            tray_rc,
            want_device_open,
            settings_panel.IsVisible(),
            activate);

        if (!quick_panel.IsVisible()) {
            if (!AnyPanelVisible()) tray_host.GpuLifecycle().OnAllPanelsHidden();
            return;
        }
        if (config->IsSavesBlocked()) {
            ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrConfigCorruptLatch)), true);
        } else if (config->LastLoadStatus() == sr::platform::ConfigLoadStatus::RecoveredFromBackup) {
            ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrConfigCorruptBackup)), true);
        }

        RepositionCompanions();
        if (cfg.device_panel_open && !quick_panel.IsRepositionMode() && !device_panel.IsVisible()) {
            OpenDevicePanel(false, false);
        }
        last_any_visible = true;
    }

    void OpenDevicePanel(bool activate = true, bool persist = true) noexcept {
        if (!tray_host.GpuLifecycle().EnsureWarm()) {
            return;
        }
        auto* gpu = tray_host.GpuLifecycle().Gpu();
        if (!gpu) return;

        if (persist) {
            SetDevicePanelPreference(true);
        }

        if (!quick_panel.IsVisible()) {
            OpenQuickPanel(false);
        }
        if (!quick_panel.IsVisible() || quick_panel.Hwnd() == nullptr) {
            return;
        }

        const auto cfg  = config->Snapshot();
        const auto snap = engine->LatestSnapshot();
        const ThemePalette pal = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, false, cfg.background_opacity);
        device_panel.SyncState(snap, cfg, pal);

        const RECT qrc = quick_panel.RestingScreenRect();
        RECT src{};
        const RECT* left_occ = nullptr;
        if (settings_panel.IsVisible() && settings_panel.Hwnd() != nullptr) {
            src = settings_panel.RestingScreenRect();
            left_occ = &src;
        }

        bool needs_clear_left = false;
        device_panel.ShowDockedTo(
            hinst,
            tray_host.Hwnd(),
            WM_APP_CHECK_DISMISS,
            *gpu,
            cfg,
            pal,
            qrc,
            left_occ,
            activate,
            &needs_clear_left);

        if (needs_clear_left && settings_panel.IsVisible()) {
            settings_panel.CancelInlineEdit();
            settings_panel.HidePanel();
        }

        if (!activate && device_panel.Hwnd() != nullptr && quick_panel.Hwnd() != nullptr) {
            ::SetWindowPos(device_panel.Hwnd(), quick_panel.Hwnd(), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }

        SyncQuickPanelStateOnly();
        last_any_visible = true;
    }

    void HideDevicePanel(bool persist = true) noexcept {
        if (persist) {
            SetDevicePanelPreference(false);
        }
        device_panel.HidePanel();
        preset_popup.HidePanel();

        if (quick_panel.IsVisible()) {
            SyncQuickPanelStateOnly();
        } else if (last_any_visible && !AnyPanelVisible()) {
            last_any_visible = false;
            tray_host.KillHostTimer(kTimerStatusToast);
            tray_host.GpuLifecycle().OnAllPanelsHidden();
        }
    }

    void OpenSettingsPanel(bool activate = true) noexcept {
        if (!tray_host.GpuLifecycle().EnsureWarm()) {
            return;
        }
        auto* gpu = tray_host.GpuLifecycle().Gpu();
        if (!gpu) return;

        const auto cfg  = config->Snapshot();
        const auto snap = engine->LatestSnapshot();
        const ThemePalette pal = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, false, cfg.background_opacity);
        settings_panel.SyncState(snap, cfg, pal);

        if (quick_panel.IsVisible() && quick_panel.Hwnd() != nullptr) {
            const RECT qrc = quick_panel.RestingScreenRect();
            settings_panel.ShowDockedLeftOf(
                hinst,
                tray_host.Hwnd(),
                WM_APP_CHECK_DISMISS,
                *gpu,
                cfg,
                pal,
                qrc,
                activate);

            if (device_panel.IsVisible() && settings_panel.Hwnd() != nullptr) {
                const RECT src = settings_panel.RestingScreenRect();
                if (!device_panel.CanFitBesideLeft(qrc, src)) {
                    device_panel.HidePanel();
                    preset_popup.HidePanel();
                } else {
                    device_panel.RepositionDockedTo(qrc, &src, nullptr);
                }
            }
            SyncQuickPanelStateOnly();
        } else {
            RECT tray_rc{};
            const bool has_tray_rc = tray_host.GetTrayIconRect(tray_rc);
            settings_panel.ShowStandalone(
                hinst,
                tray_host.Hwnd(),
                WM_APP_CHECK_DISMISS,
                *gpu,
                cfg,
                pal,
                last_tray_click_pt,
                has_tray_rc,
                tray_rc,
                activate);
        }

        last_any_visible = AnyPanelVisible();
        if (!last_any_visible) tray_host.GpuLifecycle().OnAllPanelsHidden();
    }

    void HideSettingsPanel() noexcept {
        settings_panel.CancelInlineEdit();
        settings_panel.HidePanel();

        if (device_panel.IsVisible() && quick_panel.IsVisible()) {
            RepositionDevicePanel();
        }

        if (quick_panel.IsVisible()) {
            SyncQuickPanelStateOnly();
        } else if (last_any_visible && !AnyPanelVisible()) {
            last_any_visible = false;
            tray_host.KillHostTimer(kTimerStatusToast);
            tray_host.GpuLifecycle().OnAllPanelsHidden();
        }
    }

    void DispatchEndpointVolume(
        const wchar_t*      ep_id,
        sr::audio::DataFlow flow,
        float               scalar,
        sr::audio::MuteOp   mute_op,
        uint32_t            drag_ver,
        bool                in_drag_gesture) noexcept {
        if (!engine || !ep_id || !*ep_id) return;

        if (flow != sr::audio::DataFlow::Render || !config) {
            sr::audio::AudioCommand cmd{};
            cmd.kind         = sr::audio::CommandKind::SetEndpointVolume;
            cmd.flow         = flow;
            cmd.endpoint_id  = ep_id;
            cmd.scalar       = scalar;
            cmd.mute_op      = mute_op;
            cmd.drag_version = drag_ver;
            (void)engine->PostCommand(cmd);
            return;
        }

        const auto snap = engine->LatestSnapshot();
        const auto cfg  = config->Snapshot();
        const ULONGLONG now = ::GetTickCount64();

        std::vector<sr::platform::LinkedEndpointState> states;
        if (snap) {
            states.reserve(snap->render_endpoints.size());
            for (const auto& ep : snap->render_endpoints) {
                int  vol_pct = std::clamp(static_cast<int>(std::lround(ep.volume_scalar * 100.0f)), 0, 100);
                bool muted   = ep.muted;
                for (const auto& p : pending_ep_writes_) {
                    if (now < p.expire_tick && WideEqCI(p.id, ep.id)) {
                        if (p.vol_pct >= 0) vol_pct = p.vol_pct;
                        if (p.muted >= 0)   muted   = (p.muted != 0);
                        break;
                    }
                }
                states.push_back(sr::platform::LinkedEndpointState{ ep.id, vol_pct, muted, ep.available });
            }
        }

        const int target_pct = (scalar >= 0.0f)
            ? std::clamp(static_cast<int>(std::lround(scalar * 100.0f)), 0, 100)
            : -1;

        sr::platform::LinkedMuteOp lmute = sr::platform::LinkedMuteOp::Unchanged;
        switch (mute_op) {
        case sr::audio::MuteOp::Mute:   lmute = sr::platform::LinkedMuteOp::Mute; break;
        case sr::audio::MuteOp::Unmute: lmute = sr::platform::LinkedMuteOp::Unmute; break;
        case sr::audio::MuteOp::Toggle: lmute = sr::platform::LinkedMuteOp::Toggle; break;
        default: break;
        }

        std::vector<sr::platform::LinkedWriteAction> actions;
        linked_vol_planner_.PlanEndpointWrite(
            cfg.linked_render_device_ids,
            ep_id,
            states,
            target_pct,
            lmute,
            in_drag_gesture,
            actions);

        // Always allocate one single strictly-monotonic version across QuickPanel, DevicePanel, and presets
        (void)drag_ver;
        const uint32_t eff_ver = next_linked_ver_++;
        const ULONGLONG expire = now + 450ULL;

        for (const auto& act : actions) {
            PendingEndpointWrite* slot = nullptr;
            for (auto& existing : pending_ep_writes_) {
                if (WideEqCI(existing.id, act.id)) {
                    slot = &existing;
                    break;
                }
            }
            if (slot == nullptr) {
                pending_ep_writes_.push_back(PendingEndpointWrite{ act.id, -1, -1, eff_ver, expire });
                slot = &pending_ep_writes_.back();
            }
            if (act.target_pct >= 0) {
                slot->vol_pct = act.target_pct;
            }
            if (act.mute_op == sr::platform::LinkedMuteOp::Mute) {
                slot->muted = 1;
            } else if (act.mute_op == sr::platform::LinkedMuteOp::Unmute) {
                slot->muted = 0;
            }
            slot->drag_ver    = eff_ver;
            slot->expire_tick = expire;

            sr::audio::AudioCommand cmd{};
            cmd.kind         = sr::audio::CommandKind::SetEndpointVolume;
            cmd.flow         = sr::audio::DataFlow::Render;
            cmd.endpoint_id  = act.id;
            cmd.scalar       = (act.target_pct >= 0) ? (static_cast<float>(act.target_pct) * 0.01f) : -1.0f;
            cmd.mute_op      = (act.mute_op == sr::platform::LinkedMuteOp::Mute)   ? sr::audio::MuteOp::Mute
                             : (act.mute_op == sr::platform::LinkedMuteOp::Unmute) ? sr::audio::MuteOp::Unmute
                             : sr::audio::MuteOp::Unchanged;
            cmd.drag_version = eff_ver;
            (void)engine->PostCommand(cmd);
        }

        if (!actions.empty()) {
            device_panel.ApplyOptimisticEndpoints(actions, eff_ver);
            quick_panel.ApplyOptimisticEndpoints(actions, eff_ver);
        }
    }

    void HideAllPanels() noexcept {
        linked_vol_planner_.EndDrag();
        restore_device_after_reposition = false;
        settings_panel.CancelInlineEdit();
        combo_popup.HidePanel();
        preset_popup.HidePanel();
        device_panel.HidePanel();
        settings_panel.HidePanel();
        quick_panel.CancelRepositionMode();
        quick_panel.ClearToast();
        quick_panel.HidePanel();
        tray_host.KillHostTimer(kTimerStatusToast);

        if (last_any_visible) {
            last_any_visible = false;
            tray_host.GpuLifecycle().OnAllPanelsHidden();
        }
    }

    void ToggleQuickPanel() noexcept {
        if (quick_panel.IsVisible()) {
            HideAllPanels();
        } else {
            OpenQuickPanel(true);
        }
    }

    void RenderVisiblePanels() noexcept {
        if (quick_panel.IsVisible())    (void)quick_panel.StepEntranceAnimation();
        if (device_panel.IsVisible())   (void)device_panel.StepEntranceAnimation();
        if (settings_panel.IsVisible()) (void)settings_panel.StepEntranceAnimation();

        if (quick_panel.IsVisible())    (void)quick_panel.RenderIfNeeded(false, !quick_panel.IsEntranceAnimating());
        if (device_panel.IsVisible())   (void)device_panel.RenderIfNeeded(false, !device_panel.IsEntranceAnimating());
        if (settings_panel.IsVisible()) (void)settings_panel.RenderIfNeeded(false, false);
        if (combo_popup.IsVisible())    (void)combo_popup.RenderIfNeeded(false, false);
        if (preset_popup.IsVisible())   (void)preset_popup.RenderIfNeeded(false, false);
    }

    void SetAppRoute(uint32_t pid, sr::audio::DataFlow flow, const wchar_t* ep_id, const wchar_t* key) noexcept {
        sr::audio::AudioCommand cmd{};
        cmd.kind             = sr::audio::CommandKind::SetAppRoute;
        cmd.flow             = flow;
        cmd.pid              = pid;
        cmd.endpoint_id      = ep_id ? ep_id : L"";
        cmd.app_identity_key = key ? key : L"";
        cmd.bool_flag_a      = true;
        cmd.bool_flag_b      = true;
        const auto id = engine->PostCommand(cmd);
        if (!id) {
            ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrRouteFailed)), true);
        } else if (flow == sr::audio::DataFlow::Render) {
            pending_primaries_.push_back({id, pid, std::move(cmd.endpoint_id)});
        }
    }

    static void ResetAllRoutes(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        sr::audio::AudioCommand cmd{};
        cmd.kind        = sr::audio::CommandKind::ResetAllAppRoutes;
        cmd.bool_flag_a = true;
        if (!self->engine->PostCommand(cmd)) {
            self->ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrResetRoutes)), true);
        }
    }

    void PersistEngineRouteMemory() noexcept {
        if (!engine || !config) return;
        std::vector<sr::audio::RouteMemoryEntry> entries;
        engine->ExportRouteMemory(entries);

        config->Modify([&](sr::platform::MiniConfig& c) {
            c.saved_routes.clear();
            c.saved_routes.reserve(entries.size());
            for (const auto& e : entries) {
                sr::platform::SavedRoute r{};
                r.app_identity_key = e.app_identity_key;
                r.flow             = static_cast<uint8_t>(e.flow);
                r.endpoint_id      = e.endpoint_id;
                c.saved_routes.push_back(std::move(r));
            }
        });
    }

    void ExportDiagnosticsFile() noexcept {
        (void)::CreateDirectoryW(paths_.data_dir.c_str(), nullptr);
        (void)::CreateDirectoryW(paths_.logs_dir.c_str(), nullptr);

        SYSTEMTIME st{};
        ::GetLocalTime(&st);
        wchar_t fname[96]{};
        ::swprintf_s(
            fname,
            L"\\SonicRouteMini_diag_%04u%02u%02u_%02u%02u%02u.log",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::wstring full_path = paths_.logs_dir + fname;

        if (sr::platform::DumpToFile(full_path.c_str(), 5u)) {
            ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::StatusLogsExported)), false);
            (void)::ShellExecuteW(nullptr, L"open", paths_.logs_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    // ==================== TrayHost Callbacks ====================
    static void OnTrayLeftClick(void* ctx, POINT pt) {
        auto* self = static_cast<Impl*>(ctx);
        self->last_tray_click_pt = pt;
        // Guard against taskbar click causing WM_ACTIVATE dismiss <250ms before tray left-click arrives
        if (!self->quick_panel.IsVisible() && (::GetTickCount64() - self->last_dismiss_tick_) < 250ULL) {
            return;
        }
        self->ToggleQuickPanel();
    }

    static void OnTrayRightClick(void* ctx, POINT pt) {
        auto* self = static_cast<Impl*>(ctx);
        self->last_tray_click_pt = pt;
        self->CaptureExternalForegroundPid();

        const auto snap = self->engine->LatestSnapshot();
        const auto cfg  = self->config->Snapshot();

        TrayMenuCallbacks mcb{};
        mcb.on_toggle_quick_panel = [](void* c) { static_cast<Impl*>(c)->ToggleQuickPanel(); };
        mcb.on_open_extra_panel   = [](void* c) { static_cast<Impl*>(c)->OpenSettingsPanel(true); };
        mcb.on_set_app_mute       = [](void* c, uint32_t pid, sr::audio::MuteOp op) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind    = sr::audio::CommandKind::SetAppVolume;
            cmd.flow    = sr::audio::DataFlow::Render;
            cmd.pid     = pid;
            cmd.scalar  = -1.0f;
            cmd.mute_op = op;
            (void)s->engine->PostCommand(cmd);
        };
        mcb.on_set_app_volume     = [](void* c, uint32_t pid, float scalar) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind    = sr::audio::CommandKind::SetAppVolume;
            cmd.flow    = sr::audio::DataFlow::Render;
            cmd.pid     = pid;
            cmd.scalar  = scalar;
            cmd.mute_op = sr::audio::MuteOp::Unmute;
            (void)s->engine->PostCommand(cmd);
        };
        mcb.on_set_app_route      = [](void* c, uint32_t pid, const wchar_t* ep_id, const wchar_t* key) {
            static_cast<Impl*>(c)->SetAppRoute(pid, sr::audio::DataFlow::Render, ep_id, key);
        };
        mcb.on_set_default_render = [](void* c, const wchar_t* ep_id) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind        = sr::audio::CommandKind::SetDefaultDevice;
            cmd.flow        = sr::audio::DataFlow::Render;
            cmd.endpoint_id = ep_id ? ep_id : L"";
            cmd.bool_flag_a = true;
            (void)s->engine->PostCommand(cmd);
        };
        mcb.on_toggle_mute_all_mics = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind    = sr::audio::CommandKind::SetGlobalMicMute;
            cmd.mute_op = sr::audio::MuteOp::Toggle;
            (void)s->engine->PostCommand(cmd);
        };
        mcb.on_reset_all_routes = &Impl::ResetAllRoutes;
        mcb.on_export_diagnostics = [](void* c) { static_cast<Impl*>(c)->ExportDiagnosticsFile(); };
        mcb.on_exit               = [](void* c) {
            (void)c;
            ::PostQuitMessage(0);
        };

        // Keep open panels from auto-dismissing inside TrackPopupMenuEx when SetForegroundWindow
        // moves focus to tray_host, so item 1 ("Close") accurately reflects QuickPanel state.
        self->tray_menu_open_ = true;
        ShowTrayNativeMenu(
            self->tray_host.Hwnd(),
            pt,
            self->quick_panel.IsVisible(),
            self->last_external_fg_pid,
            snap.Get(),
            cfg,
            mcb,
            self);
        self->tray_menu_open_ = false;
    }

    static void OnTrayMiddleClick(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        const auto snap = self->engine->LatestSnapshot();
        if (!snap || snap->render_endpoints.empty()) return;
        std::wstring def_id = snap->default_render_id;
        if (def_id.empty()) def_id = snap->render_endpoints[0].id;
        self->DispatchEndpointVolume(def_id.c_str(), sr::audio::DataFlow::Render, -1.0f, sr::audio::MuteOp::Toggle, 0u, false);
    }

    static void OnIpcCommand(void* ctx, const sr::platform::IpcReceivedCommand& cmd) {
        auto* self = static_cast<Impl*>(ctx);
        switch (cmd.kind) {
        case sr::platform::IpcCommandKind::ActivatePanel:
            self->ToggleQuickPanel();
            break;
        case sr::platform::IpcCommandKind::OpenPanel:
            self->OpenQuickPanel(true);
            break;
        case sr::platform::IpcCommandKind::ClosePanel:
            self->HideAllPanels();
            break;
        case sr::platform::IpcCommandKind::Exit:
            self->HideAllPanels();
            ::PostQuitMessage(0);
            break;
        case sr::platform::IpcCommandKind::Status: {
            const auto snap = self->engine->LatestSnapshot();
            sr::platform::JsonValue obj = sr::platform::JsonValue::MakeObject();
            obj.Set("pid", sr::platform::JsonValue(static_cast<uint32_t>(::GetCurrentProcessId())));
            obj.Set("panelOpen", sr::platform::JsonValue::MakeBool(self->quick_panel.IsVisible()));
            obj.Set("devicePanelOpen", sr::platform::JsonValue::MakeBool(self->device_panel.IsVisible()));
            obj.Set("settingsPanelOpen", sr::platform::JsonValue::MakeBool(self->settings_panel.IsVisible()));
            obj.Set("extraPanelOpen", sr::platform::JsonValue::MakeBool(self->device_panel.IsVisible() || self->settings_panel.IsVisible()));
            obj.Set("gpuState", sr::platform::JsonValue::MakeString(GpuStateToString(self->tray_host.GpuLifecycle().State())));
            obj.Set("activeApps", sr::platform::JsonValue(static_cast<uint32_t>(snap ? snap->apps.size() : 0u)));
            obj.Set("version", sr::platform::JsonValue::MakeString(SR_MINI_VERSION_STRING));

            const std::string json = sr::platform::WriteJson(obj, false, 0, false);
            if (!cmd.reply_pipe_name.empty()) {
                (void)sr::platform::WriteIpcReply(cmd.reply_pipe_name, json);
            }
            break;
        }
        }
    }

    static void OnAudioEvent(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        const uint32_t mask = self->pending_audio_events.exchange(0u, std::memory_order_acq_rel);
        if (mask == 0u) return;
        if (sr::audio::HasEvent(mask, sr::audio::EventMask::MirrorState) ||
            sr::audio::HasEvent(mask, sr::audio::EventMask::SnapshotChanged)) {
            self->RetireExitedMirrors();
        }

        if (sr::audio::HasEvent(mask, sr::audio::EventMask::SnapshotChanged) ||
            sr::audio::HasEvent(mask, sr::audio::EventMask::DiagnosticsChanged)) {
            if (!self->linked_vol_planner_.IsDragActive() && !self->pending_ep_writes_.empty()) {
                const ULONGLONG now = ::GetTickCount64();
                self->pending_ep_writes_.erase(
                    std::remove_if(self->pending_ep_writes_.begin(), self->pending_ep_writes_.end(),
                        [&](const PendingEndpointWrite& p) {
                            return p.drag_ver <= self->last_done_ep_ver_ || now >= p.expire_tick;
                        }),
                    self->pending_ep_writes_.end());
            }
            if (!self->linked_vol_planner_.IsDragActive()) {
                self->device_panel.RetireCompletedOptimistic(self->last_done_ep_ver_);
                self->quick_panel.RetireCompletedOptimistic(self->last_done_ep_ver_);
            }
            const auto snap = self->engine->LatestSnapshot();
            self->SyncTrayVisualsFromSnapshot(snap.Get());
            if (self->AnyPanelVisible()) {
                self->PushStateToPanels(false);
            }
        }

        if (sr::audio::HasEvent(mask, sr::audio::EventMask::PeaksUpdated)) {
            if (self->quick_panel.IsVisible())  self->quick_panel.InvalidateRender();
            if (self->device_panel.IsVisible()) self->device_panel.InvalidateRender();
        }

        if (sr::audio::HasEvent(mask, sr::audio::EventMask::EngineFault)) {
            self->ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrAudioEngineInit)), true);
        }
    }

    static void OnAudioCmdResult(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        std::vector<sr::audio::CommandResult> results;
        {
            sr::platform::SrwExclusiveGuard guard(self->cmd_res_lock);
            results.swap(self->pending_cmd_results);
        }

        bool save_routes = false;
        for (const auto& r : results) {
            using sr::audio::CommandKind;
            using sr::audio::Status;
            using sr::platform::StrId;
            if (r.kind == CommandKind::ResetAllAppRoutes) {
                if (r.status == Status::Ok) {
                    save_routes = true;
                    self->StopAllMirrors();
                    self->ShowToast(std::wstring(sr::platform::Tr(StrId::StatusRoutesReset)), false);
                } else {
                    self->ShowToast(std::wstring(sr::platform::Tr(StrId::ErrResetRoutes)), true);
                }
                continue;
            }
            if (r.kind == CommandKind::SetAppRoute) {
                const bool applied = r.status == Status::Ok || r.status == Status::PartialOrUnsaved;
                save_routes |= applied;
                auto& pending = self->pending_primaries_;
                const auto it = std::find_if(pending.begin(), pending.end(),
                    [&](const PendingPrimary& p) { return p.cmd_id == r.cmd_id; });
                if (it != pending.end()) {
                    if (applied) {
                        const auto snap = self->engine->LatestSnapshot();
                        const auto& target = it->endpoint_id.empty() && snap ? snap->default_render_id : it->endpoint_id;
                        self->StopMirrorFor(it->pid, target);
                    }
                    pending.erase(it);
                }
                if (r.status == Status::PartialOrUnsaved) {
                    self->ShowToast(std::wstring(sr::platform::Tr(StrId::ErrRoutePartial)), true);
                }
            }
            if (r.kind == CommandKind::SetEndpointVolume && r.drag_version > self->last_done_ep_ver_) {
                self->last_done_ep_ver_ = r.drag_version;
            }
            if (r.kind == CommandKind::SetAppVolume) self->quick_panel.NotifyCommandCompleted(r);
            if (r.kind == CommandKind::SetEndpointVolume) self->device_panel.NotifyCommandCompleted(r);

            if (r.status != sr::audio::Status::Ok && r.status != sr::audio::Status::PartialOrUnsaved) {
                sr::platform::StrId err_id = sr::platform::StrId::ErrRouteFailed;
                if (r.status == sr::audio::Status::DeviceNotFound) err_id = sr::platform::StrId::ErrDeviceNotFound;
                else if (r.status == sr::audio::Status::NotRoutable) err_id = sr::platform::StrId::ErrNotRoutable;
                self->ShowToast(std::wstring(sr::platform::Tr(err_id)), true);
            }
        }

        if (save_routes) {
            self->PersistEngineRouteMemory();
        }
    }

    static void OnCheckDismiss(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        if (!self->AnyPanelVisible()) return;

        HWND fg = ::GetForegroundWindow();

        // Always dismiss transient dropdown/preset menus when focus moves away from them,
        // even if QuickPanel is pinned.
        if (self->combo_popup.IsVisible() && fg != self->combo_popup.Hwnd()) {
            self->combo_popup.HidePanel();
            self->PushStateToPanels(false);
        }
        if (self->preset_popup.IsVisible() && fg != self->preset_popup.Hwnd()) {
            self->preset_popup.HidePanel();
        }

        if (self->tray_menu_open_ || self->quick_panel.IsPinned() || self->quick_panel.IsRepositionMode() ||
            self->settings_panel.IsRecordingHotkey() || self->settings_panel.IsInlineEditActive()) {
            return;
        }

        if (self->IsWindowInActivationGroup(fg)) {
            return;
        }

        self->last_dismiss_tick_ = ::GetTickCount64();
        self->HideAllPanels();
    }

    static void OnIconsReady(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        if (auto* icons = self->tray_host.GpuLifecycle().Icons()) {
            if (icons->DrainUploads() && self->quick_panel.IsVisible()) {
                self->quick_panel.InvalidateRender();
            }
        }
    }

    static void OnTimer(void* ctx, UINT_PTR timer_id) {
        auto* self = static_cast<Impl*>(ctx);
        if (timer_id == kTimerGpuCooldown) {
            self->tray_host.GpuLifecycle().OnCooldownTimerFired();
        } else if (timer_id == kTimerStatusToast) {
            self->quick_panel.ClearToast();
        }
    }

    // ==================== GPU Lifecycle Hooks ====================
    static void OnGpuArmTimer(void* ctx, uint32_t delay_ms) {
        static_cast<Impl*>(ctx)->tray_host.ArmOneShotTimer(kTimerGpuCooldown, delay_ms);
    }
    static void OnGpuKillTimer(void* ctx) {
        static_cast<Impl*>(ctx)->tray_host.KillHostTimer(kTimerGpuCooldown);
    }
    static void OnGpuSetEngineActive(void* ctx, bool active) {
        auto* self = static_cast<Impl*>(ctx);
        if (!self->engine) return;
        const bool want_meter = active && self->config->Snapshot().show_peak_meter;
        (void)self->engine->SetMeteringActive(want_meter, 33u);
        (void)self->engine->SetEndpointWatchActive(active);
        if (active) {
            (void)self->engine->RequestRefresh();
        }
    }
    static void OnGpuReleaseSurfaces(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        auto* gpu  = self->tray_host.GpuLifecycle().Gpu();
        self->combo_popup.ReleaseSurface(gpu);
        self->preset_popup.ReleaseSurface(gpu);
        self->device_panel.ReleaseSurface(gpu);
        self->settings_panel.ReleaseSurface(gpu);
        self->quick_panel.ReleaseSurface(gpu);
    }
    static void OnGpuDestroyWindows(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        auto* gpu  = self->tray_host.GpuLifecycle().Gpu();
        self->settings_panel.CancelInlineEdit();
        self->combo_popup.DestroyPanelWindow(gpu);
        self->preset_popup.DestroyPanelWindow(gpu);
        self->device_panel.DestroyPanelWindow(gpu);
        self->settings_panel.DestroyPanelWindow(gpu);
        self->quick_panel.DestroyPanelWindow(gpu);
    }
    static void OnGpuDeviceRecreated(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        auto* gpu  = self->tray_host.GpuLifecycle().Gpu();
        if (!gpu) return;
        for (PanelWindowBase* panel : std::initializer_list<PanelWindowBase*>{
                 &self->quick_panel, &self->device_panel, &self->settings_panel,
                 &self->combo_popup, &self->preset_popup}) {
            if (panel->IsVisible() && !panel->EnsureSurface(*gpu)) {
                self->HideAllPanels();
                return;
            }
        }
        self->PushStateToPanels(true);
    }
    static void OnPanelDeviceLost(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        if (!self->tray_host.GpuLifecycle().HandleDeviceLost()) {
            self->last_any_visible = false;
        }
    }

    // ==================== Popup Overlays Callbacks ====================
    static void OnComboDeviceSelected(void* ctx, size_t /*index*/, const std::wstring& id) {
        auto* self = static_cast<Impl*>(ctx);
        self->PushStateToPanels(false);
        if (self->quick_panel.IsVisible() && self->quick_panel.Hwnd() != nullptr) {
            ::SetForegroundWindow(self->quick_panel.Hwnd());
        }
        if (id.empty()) return;
        sr::audio::AudioCommand cmd{};
        cmd.kind        = sr::audio::CommandKind::SetDefaultDevice;
        cmd.flow        = sr::audio::DataFlow::Render;
        cmd.endpoint_id = id;
        cmd.bool_flag_a = true;
        (void)self->engine->PostCommand(cmd);
    }

    static void OnComboPopupClosed(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        self->PushStateToPanels(false);
        if (self->quick_panel.IsVisible() && self->quick_panel.Hwnd() != nullptr) {
            ::SetForegroundWindow(self->quick_panel.Hwnd());
        }
    }

    static void OnVolumePresetClosed(void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        HWND restore = nullptr;
        if (self->preset_target_.from_device_pnl && self->device_panel.IsVisible()) {
            restore = self->device_panel.Hwnd();
        } else if (self->quick_panel.IsVisible()) {
            restore = self->quick_panel.Hwnd();
        } else if (self->device_panel.IsVisible()) {
            restore = self->device_panel.Hwnd();
        }
        if (restore != nullptr) {
            ::SetForegroundWindow(restore);
        }
    }

    static void OnVolumePresetSelected(void* ctx, float scalar, bool toggle_mute) {
        auto* self = static_cast<Impl*>(ctx);
        if (self->preset_target_.is_endpoint) {
            self->DispatchEndpointVolume(
                self->preset_target_.endpoint_id.c_str(),
                self->preset_target_.flow,
                toggle_mute ? -1.0f : scalar,
                toggle_mute ? sr::audio::MuteOp::Toggle : sr::audio::MuteOp::Unmute,
                0u,
                false);
            return;
        }
        sr::audio::AudioCommand cmd{};
        cmd.kind    = sr::audio::CommandKind::SetAppVolume;
        cmd.flow    = sr::audio::DataFlow::Render;
        cmd.pid     = self->preset_target_.pid;
        cmd.scalar  = toggle_mute ? -1.0f : scalar;
        cmd.mute_op = toggle_mute ? sr::audio::MuteOp::Toggle : sr::audio::MuteOp::Unmute;
        (void)self->engine->PostCommand(cmd);
    }

    // ==================== Wire QuickPanel, DeviceVolumesPanel & MiniSettingsPanel Callbacks ====================
    void BindPanelCallbacks() noexcept {
        QuickPanelCallbacks qcb{};
        qcb.on_toggle_device_panel = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            if (s->device_panel.IsVisible()) {
                s->HideDevicePanel(true);
            } else {
                s->OpenDevicePanel(true, true);
            }
        };
        qcb.on_toggle_settings_panel = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            if (s->settings_panel.IsVisible()) {
                s->HideSettingsPanel();
            } else {
                s->OpenSettingsPanel(true);
            }
        };
        qcb.on_close_master_combo = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            if (s->combo_popup.IsVisible()) {
                s->combo_popup.HidePanel();
                s->PushStateToPanels(false);
            }
        };
        qcb.on_open_master_combo = [](void* c, RECT anchor_px, float width_dip) {
            auto* s   = static_cast<Impl*>(c);
            if (s->combo_popup.IsVisible()) {
                s->combo_popup.HidePanel();
                s->PushStateToPanels(false);
                return;
            }
            auto* gpu = s->tray_host.GpuLifecycle().Gpu();
            if (!gpu) return;
            const auto snap = s->engine->LatestSnapshot();
            const auto cfg  = s->config->Snapshot();
            std::vector<PopupChoiceItem> items;
            if (snap) {
                for (const auto& ep : snap->render_endpoints) {
                    if (!ep.available || IsHiddenDevice(cfg, ep.id)) continue;
                    items.push_back(PopupChoiceItem{ ep.id, EndpointLabel(cfg, ep), WideEqCI(ep.id, snap->default_render_id), false });
                }
                if (items.empty()) {
                    for (const auto& ep : snap->render_endpoints) {
                        if (!ep.available) continue;
                        items.push_back(PopupChoiceItem{ ep.id, EndpointLabel(cfg, ep), WideEqCI(ep.id, snap->default_render_id), false });
                    }
                }
            }
            if (items.empty()) return;
            const auto pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
            const ThemePalette pal = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, false, 100, false);
            s->combo_popup.ShowMenu(s->hinst, s->tray_host.Hwnd(), WM_APP_CHECK_DISMISS, *gpu, pal, pref,
                                    anchor_px, width_dip, std::move(items), &OnComboDeviceSelected, &OnComboPopupClosed, s, &OnPanelDeviceLost);
            s->PushStateToPanels(false);
        };
        qcb.on_open_volume_preset = [](void* c, POINT pt, bool is_master, uint32_t pid, const wchar_t* ep_id, float cur_vol, bool cur_muted) {
            auto* s   = static_cast<Impl*>(c);
            auto* gpu = s->tray_host.GpuLifecycle().Gpu();
            if (!gpu) return;
            s->preset_target_.is_endpoint     = is_master;
            s->preset_target_.from_device_pnl = false;
            s->preset_target_.flow            = sr::audio::DataFlow::Render;
            s->preset_target_.pid             = pid;
            s->preset_target_.endpoint_id     = ep_id ? ep_id : L"";
            const auto cfg  = s->config->Snapshot();
            const auto pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
            const ThemePalette pal = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, false, 100, false);
            s->preset_popup.ShowPresets(s->hinst, s->tray_host.Hwnd(), WM_APP_CHECK_DISMISS, *gpu, pal, pref,
                                        pt, cur_vol, cur_muted, &OnVolumePresetSelected, &OnVolumePresetClosed, s, &OnPanelDeviceLost);
        };
        qcb.on_begin_endpoint_drag = [](void* c) {
            static_cast<Impl*>(c)->linked_vol_planner_.BeginDrag();
        };
        qcb.on_end_endpoint_drag = [](void* c) {
            static_cast<Impl*>(c)->linked_vol_planner_.EndDrag();
        };
        qcb.on_set_endpoint_volume = [](void* c, const wchar_t* ep_id, sr::audio::DataFlow flow, float scalar, sr::audio::MuteOp op, uint32_t ver) {
            auto* s = static_cast<Impl*>(c);
            const bool in_drag = s->linked_vol_planner_.IsDragActive() && (op == sr::audio::MuteOp::Unchanged);
            s->DispatchEndpointVolume(ep_id, flow, scalar, op, ver, in_drag);
        };
        qcb.on_set_app_volume = [](void* c, uint32_t pid, float scalar, sr::audio::MuteOp op, uint32_t ver) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind         = sr::audio::CommandKind::SetAppVolume;
            cmd.flow         = sr::audio::DataFlow::Render;
            cmd.pid          = pid;
            cmd.scalar       = scalar;
            cmd.mute_op      = op;
            cmd.drag_version = ver;
            (void)s->engine->PostCommand(cmd);
        };
        qcb.on_set_app_route = [](void* c, uint32_t pid, sr::audio::DataFlow flow, const wchar_t* ep_id, const wchar_t* key) {
            static_cast<Impl*>(c)->SetAppRoute(pid, flow, ep_id, key);
        };
        qcb.on_toggle_app_mirror = [](void* c, uint32_t pid, const wchar_t* ep_id) {
            static_cast<Impl*>(c)->ToggleAppMirror(pid, ep_id);
        };
        qcb.on_toggle_global_mic_mute = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind    = sr::audio::CommandKind::SetGlobalMicMute;
            cmd.mute_op = sr::audio::MuteOp::Toggle;
            (void)s->engine->PostCommand(cmd);
        };
        qcb.on_refresh_requested = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            (void)s->engine->RequestRefresh();
        };
        qcb.on_height_committed = [](void* c, int height_dip) {
            auto* s = static_cast<Impl*>(c);
            s->config->Modify([height_dip](sr::platform::MiniConfig& m) {
                m.panel_height_dip = height_dip;
            });
            s->PushStateToPanels(false);
        };
        qcb.on_custom_pos_committed = [](void* c, int x_dip, int y_dip) {
            auto* s = static_cast<Impl*>(c);
            s->config->Modify([x_dip, y_dip](sr::platform::MiniConfig& m) {
                m.pos_mode     = 1;
                m.custom_x_dip = x_dip;
                m.custom_y_dip = y_dip;
            });
            s->PushStateToPanels(false);
            if (s->restore_device_after_reposition) {
                s->restore_device_after_reposition = false;
                if (s->config->Snapshot().device_panel_open && !s->device_panel.IsVisible()) {
                    s->OpenDevicePanel(false, false);
                }
            }
        };
        qcb.on_geometry_changed = [](void* c) {
            static_cast<Impl*>(c)->RepositionCompanions();
        };
        qcb.on_close_requested = [](void* c) { static_cast<Impl*>(c)->HideAllPanels(); };
        qcb.on_device_lost     = &OnPanelDeviceLost;
        quick_panel.Bind(engine, qcb, this);

        auto set_default_device_cb = [](void* c, const wchar_t* ep_id, sr::audio::DataFlow flow, bool include_comms) {
            auto* s = static_cast<Impl*>(c);
            sr::audio::AudioCommand cmd{};
            cmd.kind        = sr::audio::CommandKind::SetDefaultDevice;
            cmd.flow        = flow;
            cmd.endpoint_id = ep_id ? ep_id : L"";
            cmd.bool_flag_a = include_comms;
            (void)s->engine->PostCommand(cmd);
        };

        DeviceVolumesCallbacks dcb{};
        dcb.on_set_default_device  = set_default_device_cb;
        dcb.on_toggle_device_link  = [](void* c, const wchar_t* ep_id) {
            auto* s = static_cast<Impl*>(c);
            if (!ep_id || !*ep_id) return;
            std::wstring target(ep_id);
            s->config->Modify([&](sr::platform::MiniConfig& m) {
                auto it = std::find_if(m.linked_render_device_ids.begin(), m.linked_render_device_ids.end(),
                    [&](const std::wstring& l) { return WideEqCI(l, target); });
                if (it != m.linked_render_device_ids.end()) m.linked_render_device_ids.erase(it);
                else m.linked_render_device_ids.push_back(target);
            });
            s->PushStateToPanels(false);
        };
        dcb.on_begin_endpoint_drag = qcb.on_begin_endpoint_drag;
        dcb.on_end_endpoint_drag   = qcb.on_end_endpoint_drag;
        dcb.on_set_endpoint_volume = qcb.on_set_endpoint_volume;
        dcb.on_open_volume_preset  = [](void* c, POINT pt, const wchar_t* ep_id, sr::audio::DataFlow flow, float cur_vol, bool cur_muted) {
            auto* s   = static_cast<Impl*>(c);
            auto* gpu = s->tray_host.GpuLifecycle().Gpu();
            if (!gpu) return;
            s->preset_target_.is_endpoint     = true;
            s->preset_target_.from_device_pnl = true;
            s->preset_target_.flow            = flow;
            s->preset_target_.pid             = 0;
            s->preset_target_.endpoint_id     = ep_id ? ep_id : L"";
            const auto cfg  = s->config->Snapshot();
            const auto pref = static_cast<BackdropPreference>(std::clamp(cfg.backdrop_mode, 0, 2));
            const ThemePalette pal = BuildThemePalette(cfg.theme_mode, cfg.accent_preset, false, 100, false);
            s->preset_popup.ShowPresets(s->hinst, s->tray_host.Hwnd(), WM_APP_CHECK_DISMISS, *gpu, pal, pref,
                                        pt, cur_vol, cur_muted, &OnVolumePresetSelected, &OnVolumePresetClosed, s, &OnPanelDeviceLost);
        };
        dcb.on_close_requested = [](void* c) { static_cast<Impl*>(c)->HideDevicePanel(true); };
        dcb.on_device_lost     = &OnPanelDeviceLost;
        device_panel.Bind(engine, dcb, this);

        MiniSettingsCallbacks scb{};
        scb.on_set_default_device = set_default_device_cb;
        scb.on_toggle_device_hidden = [](void* c, const wchar_t* ep_id) {
            auto* s = static_cast<Impl*>(c);
            if (!ep_id || !*ep_id) return;
            std::wstring target(ep_id);
            s->config->Modify([&](sr::platform::MiniConfig& m) {
                auto it = std::find_if(m.hidden_device_ids.begin(), m.hidden_device_ids.end(),
                    [&](const std::wstring& h) { return WideEqCI(h, target); });
                if (it != m.hidden_device_ids.end()) m.hidden_device_ids.erase(it);
                else m.hidden_device_ids.push_back(target);
            });
            s->PushStateToPanels(false);
        };
        scb.on_set_device_alias = [](void* c, const wchar_t* ep_id, const wchar_t* alias) {
            auto* s = static_cast<Impl*>(c);
            if (!ep_id || !*ep_id) return;
            std::wstring id(ep_id);
            std::wstring al(alias ? alias : L"");
            s->config->Modify([&](sr::platform::MiniConfig& m) {
                auto it = std::find_if(m.device_aliases.begin(), m.device_aliases.end(),
                    [&](const sr::platform::DeviceAlias& a) { return WideEqCI(a.id, id); });
                if (al.empty()) {
                    if (it != m.device_aliases.end()) m.device_aliases.erase(it);
                } else {
                    if (it != m.device_aliases.end()) it->alias = al;
                    else m.device_aliases.push_back(sr::platform::DeviceAlias{ id, al });
                }
            });
            s->PushStateToPanels(false);
            s->SyncTrayVisualsFromSnapshot(s->engine->LatestSnapshot().Get());
        };
        scb.on_devices_first_open_seen = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            s->config->Modify([](sr::platform::MiniConfig& m) {
                m.devices_first_open_done = true;
            });
        };
        scb.on_show_all_hidden = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            s->config->Modify([](sr::platform::MiniConfig& m) { m.hidden_device_ids.clear(); });
            s->PushStateToPanels(false);
        };
        scb.on_reset_all_routes = &Impl::ResetAllRoutes;
        scb.on_setting_choice = [](void* c, SettingChoiceId id, int val) {
            auto* s = static_cast<Impl*>(c);
            bool need_backdrop = false;
            s->config->Modify([&](sr::platform::MiniConfig& m) {
                switch (id) {
                case SettingChoiceId::Language:
                    m.language = (val == 1) ? "zh-CN" : ((val == 2) ? "en-US" : "");
                    (void)sr::platform::SetLanguage(m.language);
                    break;
                case SettingChoiceId::Theme:
                    m.theme_mode = val;
                    need_backdrop = true;
                    break;
                case SettingChoiceId::Accent:
                    m.accent_preset = val;
                    break;
                case SettingChoiceId::Backdrop:
                    m.backdrop_mode = val;
                    need_backdrop = true;
                    break;
                case SettingChoiceId::RowStyle:
                    // UI segment 0 = Compact (row_style=1), segment 1 = Classic (row_style=0)
                    m.row_style = (val == 0) ? 1 : 0;
                    break;
                }
            });
            s->PushStateToPanels(need_backdrop);
            s->SyncTrayVisualsFromSnapshot(s->engine->LatestSnapshot().Get());
        };
        scb.on_setting_toggle = [](void* c, SettingToggleId id) {
            auto* s = static_cast<Impl*>(c);
            if (id == SettingToggleId::LaunchOnStartup) {
                const bool want = !s->config->Snapshot().launch_on_startup;
                DWORD err = 0;
                if (!sr::platform::SetAutostartEnabled(want, &err)) {
                    s->ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrAutostartFailed)), true);
                    return;
                }
                s->config->Modify([want](sr::platform::MiniConfig& m) { m.launch_on_startup = want; });
            } else if (id == SettingToggleId::ShowPeakMeter) {
                s->config->Modify([](sr::platform::MiniConfig& m) { m.show_peak_meter = !m.show_peak_meter; });
                const bool on = s->config->Snapshot().show_peak_meter && s->AnyPanelVisible();
                (void)s->engine->SetMeteringActive(on, 33u);
            }
            s->PushStateToPanels(false);
        };
        scb.on_setting_opacity = [](void* c, int opacity_percent) {
            auto* s = static_cast<Impl*>(c);
            const int clamped = std::clamp(opacity_percent, 0, 100);
            s->config->Modify([clamped](sr::platform::MiniConfig& m) {
                m.background_opacity = clamped;
            });
            // Reapply backdrop immediately so SWCA Acrylic & Mica Alt reflect the live opacity slider value
            s->PushStateToPanels(true);
        };
        scb.on_setting_hotkey = [](void* c, uint32_t mods, uint32_t vk) {
            auto* s = static_cast<Impl*>(c);
            if (vk != 0u && !s->tray_host.UpdateGlobalHotkey(mods, vk)) {
                s->ShowToast(std::wstring(sr::platform::Tr(sr::platform::StrId::ErrHotkeyConflict)), true);
                const auto prev = s->config->Snapshot();
                (void)s->tray_host.UpdateGlobalHotkey(prev.hotkey_mods, prev.hotkey_vk);
                return;
            }
            s->config->Modify([mods, vk](sr::platform::MiniConfig& m) {
                m.hotkey_mods = mods;
                m.hotkey_vk   = vk;
            });
            if (vk == 0u) {
                (void)s->tray_host.UpdateGlobalHotkey(0, 0);
            }
            s->PushStateToPanels(false);
        };
        scb.on_hotkey_recording_changed = [](void* c, bool recording) {
            auto* s = static_cast<Impl*>(c);
            if (recording) {
                // Temporarily unregister the active global hotkey so pressing the current shortcut
                // gets captured cleanly instead of toggling QuickPanel closed.
                (void)s->tray_host.UpdateGlobalHotkey(0u, 0u);
            } else {
                const auto cur = s->config->Snapshot();
                (void)s->tray_host.UpdateGlobalHotkey(cur.hotkey_mods, cur.hotkey_vk);
            }
        };
        scb.on_trigger_adjust_pos = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            if (!s->quick_panel.IsVisible()) {
                s->OpenQuickPanel(true);
            }
            if (s->settings_panel.IsVisible()) {
                s->settings_panel.CancelInlineEdit();
                s->settings_panel.HidePanel();
            }
            if (s->device_panel.IsVisible()) {
                s->restore_device_after_reposition = true;
                s->device_panel.HidePanel();
            }
            s->SyncQuickPanelStateOnly();
            s->quick_panel.BeginRepositionMode();
            if (s->quick_panel.Hwnd()) ::SetForegroundWindow(s->quick_panel.Hwnd());
        };
        scb.on_reset_panel_pos = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            s->config->Modify([](sr::platform::MiniConfig& m) {
                m.pos_mode     = 0;
                m.custom_x_dip = -1;
                m.custom_y_dip = -1;
            });
            const auto next_cfg = s->config->Snapshot();
            if (s->quick_panel.IsVisible()) {
                s->quick_panel.RepositionToConfigured(next_cfg);
            }
            s->PushStateToPanels(false);
        };
        scb.on_open_data_folder = [](void* c) {
            auto* s = static_cast<Impl*>(c);
            (void)::ShellExecuteW(nullptr, L"open", s->paths_.data_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        };
        scb.on_exit_app = [](void* c) {
            static_cast<Impl*>(c)->HideAllPanels();
            ::PostQuitMessage(0);
        };
        scb.on_close_requested = [](void* c) { static_cast<Impl*>(c)->HideSettingsPanel(); };
        scb.on_device_lost     = &OnPanelDeviceLost;
        settings_panel.Bind(&paths_, scb, this);
    }
};

UiHost::UiHost() noexcept : impl_(std::make_unique<Impl>()) {}
UiHost::~UiHost() noexcept { Shutdown(); }

bool UiHost::Initialize(
    HINSTANCE                          hinst,
    sr::audio::AudioEngine&            engine,
    sr::platform::ConfigStore&         config,
    const sr::platform::AppPaths&      paths,
    const sr::platform::InstanceNames& instance_names,
    bool                               start_minimized) {
    if (!impl_) return false;
    impl_->hinst  = hinst;
    impl_->engine = &engine;
    impl_->config = &config;
    impl_->paths_ = paths;

    const auto cfg = config.Snapshot();
    (void)sr::platform::SetLanguage(cfg.language);

    // Sync launch_on_startup checkbox truth with actual registry state (non-destructive)
    const bool reg_autostart = sr::platform::IsAutostartEnabled();
    if (reg_autostart != cfg.launch_on_startup) {
        config.Modify([reg_autostart](sr::platform::MiniConfig& m) {
            m.launch_on_startup = reg_autostart;
        }, false);
    }

    TrayHostCallbacks tcb{};
    tcb.on_tray_left_click   = &Impl::OnTrayLeftClick;
    tcb.on_tray_right_click  = &Impl::OnTrayRightClick;
    tcb.on_tray_middle_click = &Impl::OnTrayMiddleClick;
    tcb.on_ipc_command       = &Impl::OnIpcCommand;
    tcb.on_hotkey            = [](void* c) { static_cast<Impl*>(c)->ToggleQuickPanel(); };
    tcb.on_power_resume      = [](void* c) {
        auto* s = static_cast<Impl*>(c);
        s->tray_host.GpuLifecycle().ResetWarpFallback();
        if (s->engine) (void)s->engine->NotifyPowerResume();
    };
    tcb.on_theme_changed     = [](void* c) {
        auto* s = static_cast<Impl*>(c);
        if (s->AnyPanelVisible()) s->PushStateToPanels(true);
    };
    tcb.on_display_changed   = [](void* c) {
        auto* s = static_cast<Impl*>(c);
        s->tray_host.GpuLifecycle().ResetWarpFallback();
        if (s->AnyPanelVisible()) {
            if (s->quick_panel.IsVisible() && !s->quick_panel.IsRepositionMode()) {
                s->quick_panel.RepositionToConfigured(s->config->Snapshot());
            }
            s->PushStateToPanels(false);
            s->RepositionCompanions();
        }
    };
    tcb.on_audio_event       = &Impl::OnAudioEvent;
    tcb.on_audio_cmd_result  = &Impl::OnAudioCmdResult;
    tcb.on_check_dismiss     = &Impl::OnCheckDismiss;
    tcb.on_icons_ready       = &Impl::OnIconsReady;
    tcb.on_timer             = &Impl::OnTimer;
    tcb.on_session_end       = [](void* c) {
        auto* s = static_cast<Impl*>(c);
        if (s->config) (void)s->config->FlushNow(false);
    };

    if (!impl_->tray_host.Create(hinst, instance_names, tcb, impl_.get())) {
        return false;
    }

    impl_->atomic_host_hwnd.store(impl_->tray_host.Hwnd(), std::memory_order_release);

    // Configure GPU lifecycle controller (remains strictly Dormant at cold start!)
    GpuLifecycleHooks gpu_hooks{};
    gpu_hooks.on_arm_timer         = &Impl::OnGpuArmTimer;
    gpu_hooks.on_kill_timer        = &Impl::OnGpuKillTimer;
    gpu_hooks.on_set_engine_active = &Impl::OnGpuSetEngineActive;
    gpu_hooks.on_release_surfaces  = &Impl::OnGpuReleaseSurfaces;
    gpu_hooks.on_destroy_windows   = &Impl::OnGpuDestroyWindows;
    gpu_hooks.on_device_recreated  = &Impl::OnGpuDeviceRecreated;
    impl_->tray_host.GpuLifecycle().Configure(impl_->tray_host.Hwnd(), WM_APP_ICONS_READY, gpu_hooks, impl_.get());

    impl_->BindPanelCallbacks();
    impl_->SyncHotkey(cfg);
    impl_->SyncTrayVisualsFromSnapshot(engine.LatestSnapshot().Get());

    impl_->initialized = true;

    // Drain any early audio events that arrived before TrayHostWindow creation
    if (impl_->pending_audio_events.load(std::memory_order_acquire) != 0u) {
        (void)::PostMessageW(impl_->tray_host.Hwnd(), WM_APP_AUDIO_EVENT, 0, 0);
    }

    if (!start_minimized) {
        impl_->OpenQuickPanel(true);
    }

    return true;
}

int UiHost::RunMessageLoop() {
    if (!impl_ || !impl_->initialized) {
        return 1;
    }

    MSG msg{};
    for (;;) {
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            if (msg.message == WM_QUIT) {
                return static_cast<int>(msg.wParam);
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }

        // Render any dirty or actively animating visible panels
        if (impl_->AnyPanelVisible()) {
            impl_->RenderVisiblePanels();
        }

        // Zero-idle-CPU wait strategy:
        //   - When hidden OR visible-but-static: block INFINITE on Win32 message queue (0% CPU, 0 wakeups!)
        //   - During short ~190ms GPU entrance animations: pace smoothly at ~144Hz (7ms) without multi-swapchain VSync lock
        //   - While peak meters or row drawer are active: pace via DXGI WaitableSwapChain handle
        const bool any_entrance_anim = (impl_->quick_panel.IsVisible() && impl_->quick_panel.IsEntranceAnimating())
                                    || (impl_->device_panel.IsVisible() && impl_->device_panel.IsEntranceAnimating())
                                    || (impl_->settings_panel.IsVisible() && impl_->settings_panel.IsEntranceAnimating());

        HANDLE wait_handles[2]{};
        DWORD  wait_count = 0;

        if (!any_entrance_anim) {
            if (impl_->quick_panel.IsVisible() && impl_->quick_panel.NeedsAnimation()) {
                if (HANDLE h = impl_->quick_panel.WaitableHandle()) {
                    wait_handles[wait_count++] = h;
                }
            }
            if (impl_->device_panel.IsVisible() && impl_->device_panel.NeedsAnimation()) {
                if (HANDLE h = impl_->device_panel.WaitableHandle()) {
                    wait_handles[wait_count++] = h;
                }
            }
        }

        const bool any_dirty = (impl_->quick_panel.IsVisible() && impl_->quick_panel.IsDirty())
                            || (impl_->device_panel.IsVisible() && impl_->device_panel.IsDirty())
                            || (impl_->settings_panel.IsVisible() && impl_->settings_panel.IsDirty())
                            || (impl_->combo_popup.IsVisible() && impl_->combo_popup.IsDirty())
                            || (impl_->preset_popup.IsVisible() && impl_->preset_popup.IsDirty());

        const DWORD timeout_ms = any_dirty ? 0u : (any_entrance_anim ? 7u : ((wait_count > 0u) ? 33u : INFINITE));

        (void)::MsgWaitForMultipleObjectsEx(
            wait_count,
            wait_count > 0u ? wait_handles : nullptr,
            timeout_ms,
            QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);
    }
}

void UiHost::Shutdown() {
    if (!impl_) return;
    impl_->atomic_host_hwnd.store(nullptr, std::memory_order_release);
    if (impl_->initialized) {
        impl_->StopAllMirrors();
        impl_->HideAllPanels();
        impl_->engine->DrainAndStop();
        Impl::OnAudioCmdResult(impl_.get());
        impl_->tray_host.Destroy();
        impl_->engine = nullptr;
        impl_->config = nullptr;
        impl_->initialized = false;
    }
}

void UiHost::AudioEventThunk(
    void*    user_ctx,
    uint32_t event_mask,
    uint64_t /*generation*/,
    int32_t  /*hr_or_detail*/) noexcept {
    auto* host = static_cast<UiHost*>(user_ctx);
    if (!host || !host->impl_ || event_mask == 0u) return;

    const uint32_t prev = host->impl_->pending_audio_events.fetch_or(event_mask, std::memory_order_acq_rel);
    if (prev == 0u) {
        HWND hwnd = host->impl_->atomic_host_hwnd.load(std::memory_order_acquire);
        if (hwnd != nullptr) {
            (void)::PostMessageW(hwnd, WM_APP_AUDIO_EVENT, 0, 0);
        }
    }
}

void UiHost::AudioCommandThunk(
    void*                           user_ctx,
    const sr::audio::CommandResult& result) noexcept {
    auto* host = static_cast<UiHost*>(user_ctx);
    if (!host || !host->impl_) return;

    bool should_post = false;
    {
        sr::platform::SrwExclusiveGuard guard(host->impl_->cmd_res_lock);
        should_post = host->impl_->pending_cmd_results.empty();
        if (host->impl_->pending_cmd_results.size() < 64u ||
            result.kind == sr::audio::CommandKind::SetAppRoute ||
            result.kind == sr::audio::CommandKind::ResetAllAppRoutes) {
            host->impl_->pending_cmd_results.push_back(result);
        }
    }

    if (should_post) {
        HWND hwnd = host->impl_->atomic_host_hwnd.load(std::memory_order_acquire);
        if (hwnd != nullptr) {
            (void)::PostMessageW(hwnd, WM_APP_AUDIO_CMD_RES, 0, 0);
        }
    }
}

} // namespace sr::ui
