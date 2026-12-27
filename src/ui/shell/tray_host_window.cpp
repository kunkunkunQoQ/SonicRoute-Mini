#include "shell/tray_host_window.hpp"

#include "sr_platform/i18n.hpp"
#include "sr_platform/ring_log.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <vector>

namespace sr::ui {

namespace {

constexpr UINT kTrayIconId   = 1u;
constexpr WORD kAppIconResId = 101u;

float DistToSegment(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float abx = bx - ax;
    const float aby = by - ay;
    const float len2 = abx * abx + aby * aby;
    float t = 0.0f;
    if (len2 > 1e-6f) {
        t = std::clamp(((px - ax) * abx + (py - ay) * aby) / len2, 0.0f, 1.0f);
    }
    const float dx = px - (ax + abx * t);
    const float dy = py - (ay + aby * t);
    return std::sqrt(dx * dx + dy * dy);
}

uint32_t AlphaOverPremul(uint32_t dst_bgra, uint8_t src_r, uint8_t src_g, uint8_t src_b, float src_a_f) noexcept {
    const float sa = std::clamp(src_a_f, 0.0f, 1.0f);
    if (sa <= 0.002f) return dst_bgra;

    const float da = static_cast<float>((dst_bgra >> 24) & 0xFFu) / 255.0f;
    const float dr = static_cast<float>((dst_bgra >> 16) & 0xFFu) / 255.0f;
    const float dg = static_cast<float>((dst_bgra >> 8) & 0xFFu) / 255.0f;
    const float db = static_cast<float>(dst_bgra & 0xFFu) / 255.0f;

    const float sr = (static_cast<float>(src_r) / 255.0f) * sa;
    const float sg = (static_cast<float>(src_g) / 255.0f) * sa;
    const float sb = (static_cast<float>(src_b) / 255.0f) * sa;

    const float inv = 1.0f - sa;
    const float oa  = std::clamp(sa + da * inv, 0.0f, 1.0f);
    const float or_ = std::clamp(sr + dr * inv, 0.0f, 1.0f);
    const float og  = std::clamp(sg + dg * inv, 0.0f, 1.0f);
    const float ob  = std::clamp(sb + db * inv, 0.0f, 1.0f);

    return (static_cast<uint32_t>(std::lround(oa  * 255.0f)) << 24)
         | (static_cast<uint32_t>(std::lround(or_ * 255.0f)) << 16)
         | (static_cast<uint32_t>(std::lround(og  * 255.0f)) << 8)
         |  static_cast<uint32_t>(std::lround(ob  * 255.0f));
}

} // namespace

bool TrayHostWindow::Create(
    HINSTANCE                          hinst,
    const sr::platform::InstanceNames& instance_names,
    const TrayHostCallbacks&           callbacks,
    void*                              cb_ctx) {
    hinst_      = hinst;
    class_name_ = instance_names.host_window_name;
    callbacks_  = callbacks;
    cb_ctx_     = cb_ctx;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &WndProcStatic;
    wc.hInstance     = hinst_;
    wc.hIcon         = static_cast<HICON>(::LoadImageW(hinst_, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm       = static_cast<HICON>(::LoadImageW(hinst_, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.lpszClassName = class_name_.c_str();
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        sr::platform::LogFmt(sr::platform::LogLevel::Error, "tray", "RegisterClassExW failed: %lu", ::GetLastError());
        return false;
    }

    taskbar_created_msg_ = ::RegisterWindowMessageW(L"TaskbarCreated");

    // Invisible TOP-LEVEL window (NOT HWND_MESSAGE) so it receives TaskbarCreated,
    // WM_SETTINGCHANGE, WM_POWERBROADCAST, WM_DISPLAYCHANGE, WM_HOTKEY, and WM_COPYDATA!
    hwnd_ = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        class_name_.c_str(),
        class_name_.c_str(),
        WS_POPUP,
        0,
        0,
        0,
        0,
        nullptr,
        nullptr,
        hinst_,
        this);
    if (hwnd_ == nullptr) {
        sr::platform::LogFmt(sr::platform::LogLevel::Error, "tray", "CreateWindowExW failed: %lu", ::GetLastError());
        return false;
    }

    last_dark_taskbar_ = QueryTaskbarDarkMode();
    last_muted_state_  = false;
    tray_icon_         = CreateAdaptedTrayIcon(last_dark_taskbar_, last_muted_state_);
    cached_tooltip_.assign(sr::platform::Tr(sr::platform::StrId::AppName));

    if (!AddOrRestoreTrayIcon()) {
        ScheduleTrayAddRetry();
    }
    return true;
}

void TrayHostWindow::Destroy() noexcept {
    wheel_hook_.Shutdown();
    gpu_lifecycle_.ReclaimAllNow();
    // UiHost releases the engine before the tray and GPU destructors run.
    gpu_lifecycle_.Configure(nullptr, 0, {}, nullptr);

    if (hwnd_ != nullptr) {
        if (hotkey_registered_) {
            ::UnregisterHotKey(hwnd_, kGlobalHotkeyId);
            hotkey_registered_ = false;
        }
        ::KillTimer(hwnd_, kTimerGpuCooldown);
        ::KillTimer(hwnd_, kTimerStatusToast);
        ::KillTimer(hwnd_, kTimerTrayAddRetry);
        RemoveTrayIcon();
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }

    if (tray_icon_ != nullptr) {
        ::DestroyIcon(tray_icon_);
        tray_icon_ = nullptr;
    }

    if (!class_name_.empty() && hinst_ != nullptr) {
        ::UnregisterClassW(class_name_.c_str(), hinst_);
        class_name_.clear();
    }
    callbacks_ = {};
    cb_ctx_ = nullptr;
}

bool TrayHostWindow::QueryTaskbarDarkMode() const noexcept {
    sr::platform::UniqueRegKey key;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            KEY_QUERY_VALUE,
            key.Put()) != ERROR_SUCCESS) {
        return true;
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
        return val == 0;
    }
    return true;
}

HICON TrayHostWindow::CreateAdaptedTrayIcon(bool dark_taskbar, bool muted) noexcept {
    // Verbatim mainline Shell/Tray.cs: load official embedded SonicRoute headphones icon
    // at 2x SM_CXSMICON (clamped 32..64) and adapt cleanly for dark/light taskbar via pure GDI (ZERO WIC/D2D).
    const int px = std::clamp(::GetSystemMetrics(SM_CXSMICON) * 2, 32, 64);
    HICON base_icon = static_cast<HICON>(::LoadImageW(
        hinst_,
        MAKEINTRESOURCEW(kAppIconResId),
        IMAGE_ICON,
        px,
        px,
        LR_DEFAULTCOLOR));
    if (base_icon == nullptr) {
        return nullptr;
    }

    if (!dark_taskbar && !muted) {
        return base_icon;
    }

    ICONINFO ii{};
    if (::GetIconInfo(base_icon, &ii) == FALSE) {
        return base_icon;
    }

    BITMAP bm{};
    HICON result_icon = nullptr;
    HDC screen_dc     = ::GetDC(nullptr);

    if (screen_dc != nullptr &&
        ii.hbmColor != nullptr &&
        ::GetObjectW(ii.hbmColor, sizeof(bm), &bm) != 0 &&
        bm.bmWidth >= 1 && bm.bmWidth <= 256 &&
        bm.bmHeight >= 1 && bm.bmHeight <= 256) {
        const int w = bm.bmWidth;
        const int h = bm.bmHeight;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = w;
        bmi.bmiHeader.biHeight      = -h; // top-down
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        std::vector<uint32_t> pixels(static_cast<size_t>(w) * static_cast<size_t>(h));
        if (::GetDIBits(screen_dc, ii.hbmColor, 0, static_cast<UINT>(h), pixels.data(), &bmi, DIB_RGB_COLORS) == h) {
            for (uint32_t& p : pixels) {
                uint32_t a = (p >> 24) & 0xFFu;
                if (muted) {
                    a = (a * 170u + 127u) / 255u;
                }
                if (dark_taskbar) {
                    // Preserve premultiplied alpha when recoloring the official black glyph to crisp white
                    p = a * 0x01010101u;
                } else {
                    p = (a << 24);
                }
            }

            if (muted) {
                // Composite a clean red muted badge with white X in the bottom-right corner
                const float fw       = static_cast<float>(w);
                const float fh       = static_cast<float>(h);
                const float cx       = fw * 0.74f;
                const float cy       = fh * 0.74f;
                const float radius   = std::min(fw, fh) * 0.24f;
                const float x_arm    = radius * 0.44f;
                const float x_stroke = std::max(1.0f, radius * 0.16f);

                for (int py = 0; py < h; ++py) {
                    const float fy = static_cast<float>(py) + 0.5f;
                    for (int px_i = 0; px_i < w; ++px_i) {
                        const float fx = static_cast<float>(px_i) + 0.5f;
                        const float dist_c = std::sqrt((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
                        const float circle_cov = std::clamp(0.5f - (dist_c - radius), 0.0f, 1.0f);
                        if (circle_cov <= 0.002f) continue;

                        uint32_t& dst = pixels[static_cast<size_t>(py) * static_cast<size_t>(w) + static_cast<size_t>(px_i)];
                        dst = AlphaOverPremul(dst, 224u, 52u, 52u, circle_cov);

                        const float d1 = DistToSegment(fx, fy, cx - x_arm, cy - x_arm, cx + x_arm, cy + x_arm) - x_stroke;
                        const float d2 = DistToSegment(fx, fy, cx + x_arm, cy - x_arm, cx - x_arm, cy + x_arm) - x_stroke;
                        const float x_cov = std::clamp(0.5f - std::min(d1, d2), 0.0f, 1.0f) * circle_cov;
                        if (x_cov > 0.002f) {
                            dst = AlphaOverPremul(dst, 255u, 255u, 255u, x_cov);
                        }
                    }
                }
            }

            if (::SetDIBits(screen_dc, ii.hbmColor, 0, static_cast<UINT>(h), pixels.data(), &bmi, DIB_RGB_COLORS) == h) {
                result_icon = ::CreateIconIndirect(&ii);
            }
        }
    }

    if (screen_dc != nullptr)   ::ReleaseDC(nullptr, screen_dc);
    if (ii.hbmMask != nullptr)  ::DeleteObject(ii.hbmMask);
    if (ii.hbmColor != nullptr) ::DeleteObject(ii.hbmColor);

    if (result_icon != nullptr) {
        ::DestroyIcon(base_icon);
        return result_icon;
    }
    return base_icon;
}

bool TrayHostWindow::AddOrRestoreTrayIcon() noexcept {
    if (hwnd_ == nullptr) {
        return false;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hwnd_;
    nid.uID              = kTrayIconId;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY_ICON;
    nid.hIcon            = tray_icon_;
    ::wcsncpy_s(nid.szTip, cached_tooltip_.c_str(), _TRUNCATE);

    if (::Shell_NotifyIconW(NIM_ADD, &nid) == FALSE) {
        return false;
    }
    nid.uVersion = NOTIFYICON_VERSION_4;
    v4_active_ = (::Shell_NotifyIconW(NIM_SETVERSION, &nid) != FALSE);
    tray_added_ = true;
    tray_add_retries_ = 0u;
    ::KillTimer(hwnd_, kTimerTrayAddRetry);
    wheel_hook_.UpdateIconIdentifier(MakeIconIdentifier());
    return true;
}

void TrayHostWindow::ScheduleTrayAddRetry() noexcept {
    if (hwnd_ == nullptr || tray_added_) {
        return;
    }
    constexpr uint32_t kMaxTrayAddRetries = 5u;
    if (tray_add_retries_ >= kMaxTrayAddRetries) {
        sr::platform::Log(sr::platform::LogLevel::Warn, "tray", "Shell_NotifyIconW(NIM_ADD) failed after 5 retries");
        return;
    }
    static constexpr uint32_t kDelaysMs[kMaxTrayAddRetries] = { 1000u, 2000u, 4000u, 8000u, 8000u };
    const uint32_t delay = kDelaysMs[tray_add_retries_++];
    ArmOneShotTimer(kTimerTrayAddRetry, delay);
}

void TrayHostWindow::RemoveTrayIcon() noexcept {
    if (!tray_added_ || hwnd_ == nullptr) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd   = hwnd_;
    nid.uID    = kTrayIconId;
    (void)::Shell_NotifyIconW(NIM_DELETE, &nid);
    tray_added_ = false;
}

void TrayHostWindow::UpdateTrayIcon(bool muted, bool force_rebuild) noexcept {
    const bool dark_tb = QueryTaskbarDarkMode();
    if (!force_rebuild && dark_tb == last_dark_taskbar_ && muted == last_muted_state_ && tray_icon_ != nullptr) {
        return;
    }
    last_dark_taskbar_ = dark_tb;
    last_muted_state_  = muted;

    HICON next_icon = CreateAdaptedTrayIcon(dark_tb, muted);
    if (next_icon == nullptr) {
        return;
    }
    HICON prev = tray_icon_;
    tray_icon_ = next_icon;

    if (tray_added_ && hwnd_ != nullptr) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = hwnd_;
        nid.uID    = kTrayIconId;
        nid.uFlags = NIF_ICON | NIF_SHOWTIP;
        nid.hIcon  = tray_icon_;
        (void)::Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    if (prev != nullptr) {
        ::DestroyIcon(prev);
    }
}

void TrayHostWindow::UpdateTooltip(std::wstring_view text) noexcept {
    std::wstring clamped(text);
    if (clamped.size() > 127) {
        clamped.resize(127);
    }
    if (clamped == cached_tooltip_) {
        return;
    }
    cached_tooltip_ = std::move(clamped);

    if (tray_added_ && hwnd_ != nullptr) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = hwnd_;
        nid.uID    = kTrayIconId;
        nid.uFlags = NIF_TIP | NIF_SHOWTIP;
        ::wcsncpy_s(nid.szTip, cached_tooltip_.c_str(), _TRUNCATE);
        (void)::Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

NOTIFYICONIDENTIFIER TrayHostWindow::MakeIconIdentifier() const noexcept {
    NOTIFYICONIDENTIFIER id{};
    id.cbSize = sizeof(id);
    id.hWnd   = hwnd_;
    id.uID    = kTrayIconId;
    return id;
}

bool TrayHostWindow::GetTrayIconRect(RECT& out_rect) const noexcept {
    if (hwnd_ == nullptr) return false;
    NOTIFYICONIDENTIFIER id = MakeIconIdentifier();
    return SUCCEEDED(::Shell_NotifyIconGetRect(&id, &out_rect));
}

bool TrayHostWindow::UpdateGlobalHotkey(uint32_t mods, uint32_t vk) noexcept {
    if (hwnd_ == nullptr) return false;

    if (hotkey_registered_ && hotkey_mods_ == mods && hotkey_vk_ == vk) {
        return true;
    }
    if (hotkey_registered_) {
        ::UnregisterHotKey(hwnd_, kGlobalHotkeyId);
        hotkey_registered_ = false;
    }
    hotkey_mods_ = mods;
    hotkey_vk_   = vk;

    if (vk == 0u) {
        return true;
    }

    const UINT win_mods = (mods & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN)) | MOD_NOREPEAT;
    if (::RegisterHotKey(hwnd_, kGlobalHotkeyId, win_mods, vk) != FALSE) {
        hotkey_registered_ = true;
        return true;
    }
    sr::platform::LogFmt(
        sr::platform::LogLevel::Warn,
        "tray",
        "RegisterHotKey failed (mods=0x%X, vk=0x%X, err=%lu)",
        static_cast<unsigned>(win_mods),
        static_cast<unsigned>(vk),
        static_cast<unsigned long>(::GetLastError()));
    return false;
}

void TrayHostWindow::ArmOneShotTimer(UINT_PTR timer_id, uint32_t delay_ms) noexcept {
    if (hwnd_ != nullptr) {
        ::SetTimer(hwnd_, timer_id, delay_ms > 0u ? delay_ms : 1u, nullptr);
    }
}

void TrayHostWindow::KillHostTimer(UINT_PTR timer_id) noexcept {
    if (hwnd_ != nullptr) {
        ::KillTimer(hwnd_, timer_id);
    }
}

LRESULT CALLBACK TrayHostWindow::WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    TrayHostWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<TrayHostWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<TrayHostWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->WndProc(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TrayHostWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (taskbar_created_msg_ != 0 && msg == taskbar_created_msg_) {
        tray_added_ = false;
        tray_add_retries_ = 0u;
        UpdateTrayIcon(last_muted_state_, true);
        if (!AddOrRestoreTrayIcon()) {
            ScheduleTrayAddRetry();
        }
        return 0;
    }

    switch (msg) {
    case WM_APP_TRAY_ICON: {
        const UINT evt = LOWORD(lParam);
        POINT pt{};
        if (v4_active_) {
            pt = POINT{ GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam) };
            if (pt.x == 0 && pt.y == 0) {
                ::GetCursorPos(&pt);
            }
        } else {
            ::GetCursorPos(&pt);
        }
        if (evt == WM_MOUSEMOVE || evt == NIN_POPUPOPEN) {
            wheel_hook_.NotifyExplorerHover(pt);
        } else if (evt == WM_LBUTTONUP || evt == NIN_SELECT) {
            // NOTIFYICON_VERSION_4 fires WM_LBUTTONUP + NIN_SELECT within <10ms for a single click.
            // Consume the pair cleanly on duplicate (resetting last_left_evt_ = 0) so a rapid second click
            // is never swallowed.
            const ULONGLONG now = ::GetTickCount64();
            const bool duplicate = (last_left_evt_ != 0u && last_left_evt_ != evt && (now - last_left_tick_) < 120ULL);
            if (duplicate) {
                last_left_evt_  = 0u;
                last_left_tick_ = 0ULL;
            } else {
                last_left_evt_  = evt;
                last_left_tick_ = now;
                if (callbacks_.on_tray_left_click) {
                    callbacks_.on_tray_left_click(cb_ctx_, pt);
                }
            }
        } else if (evt == NIN_KEYSELECT) {
            if (callbacks_.on_tray_left_click) {
                callbacks_.on_tray_left_click(cb_ctx_, pt);
            }
        } else if (evt == WM_RBUTTONUP || evt == WM_CONTEXTMENU) {
            const ULONGLONG now = ::GetTickCount64();
            const bool duplicate = (last_context_evt_ != 0u && last_context_evt_ != evt && (now - last_context_tick_) < 150ULL);
            if (duplicate) {
                last_context_evt_  = 0u;
                last_context_tick_ = 0ULL;
            } else {
                last_context_evt_  = evt;
                last_context_tick_ = now;
                if (callbacks_.on_tray_right_click) {
                    callbacks_.on_tray_right_click(cb_ctx_, pt);
                }
            }
        } else if (evt == WM_MBUTTONUP) {
            if (callbacks_.on_tray_middle_click) {
                callbacks_.on_tray_middle_click(cb_ctx_);
            }
        }
        return 0;
    }

    case WM_APP_TRAY_WHEEL: {
        const auto bucket = static_cast<WheelBucket>(wParam);
        const int32_t delta = wheel_hook_.ConsumeBucketDelta(bucket);
        if (delta != 0 && callbacks_.on_tray_wheel) {
            callbacks_.on_tray_wheel(cb_ctx_, bucket, delta);
        }
        return 0;
    }

    case WM_COPYDATA: {
        sr::platform::IpcReceivedCommand cmd{};
        if (sr::platform::TryParseIpcCopyData(lParam, cmd)) {
            if (callbacks_.on_ipc_command) {
                callbacks_.on_ipc_command(cb_ctx_, cmd);
            }
            return TRUE;
        }
        return FALSE;
    }

    case WM_HOTKEY:
        if (static_cast<int>(wParam) == kGlobalHotkeyId && callbacks_.on_hotkey) {
            callbacks_.on_hotkey(cb_ctx_);
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            if (callbacks_.on_power_resume) {
                callbacks_.on_power_resume(cb_ctx_);
            }
        }
        return TRUE;

    case WM_SETTINGCHANGE: {
        const wchar_t* section = reinterpret_cast<const wchar_t*>(lParam);
        if (wParam == SPI_SETWORKAREA || (section != nullptr && ::wcscmp(section, L"TraySettings") == 0)) {
            wheel_hook_.InvalidateIconRectCache();
            if (callbacks_.on_display_changed) {
                callbacks_.on_display_changed(cb_ctx_);
            }
            return 0;
        }
        if (section == nullptr ||
            ::wcscmp(section, L"ImmersiveColorSet") == 0 ||
            ::wcscmp(section, L"WindowsThemeElement") == 0 ||
            wParam == SPI_SETHIGHCONTRAST) {
            UpdateTrayIcon(last_muted_state_, false);
            wheel_hook_.InvalidateIconRectCache();
            if (callbacks_.on_theme_changed) {
                callbacks_.on_theme_changed(cb_ctx_);
            }
        }
        return 0;
    }

    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        wheel_hook_.InvalidateIconRectCache();
        UpdateTrayIcon(last_muted_state_, true);
        if (callbacks_.on_display_changed) {
            callbacks_.on_display_changed(cb_ctx_);
        }
        return 0;

    case WM_APP_AUDIO_EVENT:
        if (callbacks_.on_audio_event) {
            callbacks_.on_audio_event(cb_ctx_);
        }
        return 0;

    case WM_APP_AUDIO_CMD_RES:
        if (callbacks_.on_audio_cmd_result) {
            callbacks_.on_audio_cmd_result(cb_ctx_);
        }
        return 0;

    case WM_APP_CHECK_DISMISS:
        if (callbacks_.on_check_dismiss) {
            callbacks_.on_check_dismiss(cb_ctx_);
        }
        return 0;

    case WM_APP_ICONS_READY:
        if (callbacks_.on_icons_ready) {
            callbacks_.on_icons_ready(cb_ctx_);
        }
        return 0;

    case WM_TIMER:
        ::KillTimer(hwnd, wParam); // All host timers are strictly one-shot
        if (wParam == kTimerTrayAddRetry) {
            if (!tray_added_ && !AddOrRestoreTrayIcon()) {
                ScheduleTrayAddRetry();
            }
            return 0;
        }
        if (callbacks_.on_timer) {
            callbacks_.on_timer(cb_ctx_, wParam);
        }
        return 0;

    case WM_ENDSESSION:
        if (wParam != FALSE && callbacks_.on_session_end) {
            callbacks_.on_session_end(cb_ctx_);
        }
        return 0;

    default:
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace sr::ui
