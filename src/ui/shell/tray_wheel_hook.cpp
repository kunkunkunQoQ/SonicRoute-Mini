#include "shell/tray_wheel_hook.hpp"

#include <cwchar>

namespace sr::ui {

namespace {

constexpr ULONGLONG kIconRectCacheMs    = 30000ULL;
constexpr ULONGLONG kHoverAnchorTtlMs   = 2500ULL;
constexpr LONG      kIconHitPadPx       = 6;
constexpr LONG      kHoverHitRadiusPx   = 28;
constexpr LONG      kHoverClearRadiusPx = 42;

bool EqualsClassName(const wchar_t* cls, const wchar_t* target) noexcept {
    return ::wcscmp(cls, target) == 0;
}

} // namespace

TrayWheelHook* TrayWheelHook::s_active_instance_ = nullptr;

void TrayWheelHook::Configure(
    HWND                        target_hwnd,
    UINT                        notify_msg,
    const NOTIFYICONIDENTIFIER& icon_id,
    int                         mode,
    bool                        paused) noexcept {
    target_hwnd_ = target_hwnd;
    notify_msg_  = notify_msg;
    icon_id_     = icon_id;
    mode_        = mode;
    paused_      = paused;

    const bool should_install = (target_hwnd_ != nullptr) && (mode_ != 0) && !paused_;
    if (should_install && hook_ == nullptr) {
        s_active_instance_ = this;
        hook_ = ::SetWindowsHookExW(WH_MOUSE_LL, &LowLevelMouseProc, nullptr, 0);
        if (hook_ == nullptr) {
            s_active_instance_ = nullptr;
        }
    } else if (!should_install && hook_ != nullptr) {
        Shutdown();
    }
}

void TrayWheelHook::UpdateIconIdentifier(const NOTIFYICONIDENTIFIER& icon_id) noexcept {
    icon_id_ = icon_id;
    InvalidateIconRectCache();
}

void TrayWheelHook::InvalidateIconRectCache() noexcept {
    icon_rect_valid_ = false;
    icon_rect_tick_  = 0;
}

void TrayWheelHook::NotifyExplorerHover(POINT pt) noexcept {
    hover_anchor_ = pt;
    hover_valid_  = true;
    hover_tick_   = ::GetTickCount64();
}

void TrayWheelHook::Shutdown() noexcept {
    if (hook_ != nullptr) {
        ::UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
    }
    if (s_active_instance_ == this) {
        s_active_instance_ = nullptr;
    }
    for (auto& d : bucket_deltas_) {
        d.store(0, std::memory_order_relaxed);
    }
    hover_valid_     = false;
    icon_rect_valid_ = false;
}

int32_t TrayWheelHook::ConsumeBucketDelta(WheelBucket bucket) noexcept {
    const auto idx = static_cast<size_t>(bucket);
    if (idx >= static_cast<size_t>(WheelBucket::Count)) {
        return 0;
    }
    return bucket_deltas_[idx].exchange(0, std::memory_order_acq_rel);
}

LRESULT CALLBACK TrayWheelHook::LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept {
    if (nCode < 0 || (wParam != WM_MOUSEWHEEL && wParam != WM_MOUSEMOVE)) {
        return ::CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    TrayWheelHook* inst = s_active_instance_;
    if (inst == nullptr || lParam == 0) {
        return ::CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
    return inst->HandleMouseEvent(wParam, *ms);
}

LRESULT TrayWheelHook::HandleMouseEvent(WPARAM wParam, const MSLLHOOKSTRUCT& ms) noexcept {
    if (wParam == WM_MOUSEMOVE) {
        if (hover_valid_) {
            const LONG dx = ms.pt.x - hover_anchor_.x;
            const LONG dy = ms.pt.y - hover_anchor_.y;
            if (dx > kHoverClearRadiusPx || dx < -kHoverClearRadiusPx ||
                dy > kHoverClearRadiusPx || dy < -kHoverClearRadiusPx) {
                hover_valid_ = false;
            }
        }
        return ::CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(&ms));
    }

    // WM_MOUSEWHEEL path
    const int32_t delta = static_cast<int32_t>(static_cast<int16_t>(HIWORD(ms.mouseData)));
    if (delta == 0 || target_hwnd_ == nullptr || mode_ == 0 || paused_) {
        return ::CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(&ms));
    }

    if (!IsPointOverTrayTarget(ms.pt)) {
        return ::CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(&ms));
    }

    const bool shift = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt   = (::GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

    WheelBucket bucket = WheelBucket::Plain;
    if (alt && shift) {
        bucket = WheelBucket::AltShift;
    } else if (alt) {
        bucket = WheelBucket::Alt;
    } else if (shift) {
        bucket = WheelBucket::Shift;
    }

    const auto idx = static_cast<size_t>(bucket);
    const int32_t prev = bucket_deltas_[idx].fetch_add(delta, std::memory_order_acq_rel);
    if (prev == 0) {
        (void)::PostMessageW(target_hwnd_, notify_msg_, static_cast<WPARAM>(bucket), 0);
    }

    // Swallow ONLY Shift+Wheel to avoid taskbar horizontal/button scroll interference
    if (bucket == WheelBucket::Shift) {
        return 1;
    }

    return ::CallNextHookEx(nullptr, HC_ACTION, wParam, reinterpret_cast<LPARAM>(&ms));
}

bool TrayWheelHook::IsOverTaskbarOrOverflowWindow(POINT pt) const noexcept {
    HWND hwnd = ::WindowFromPoint(pt);
    if (hwnd == nullptr) {
        return false;
    }
    HWND root = ::GetAncestor(hwnd, GA_ROOT);
    if (root != nullptr) {
        hwnd = root;
    }
    wchar_t cls[64]{};
    if (::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) {
        return false;
    }
    if (EqualsClassName(cls, L"NotifyIconOverflowWindow") ||
        EqualsClassName(cls, L"TopLevelWindowForOverflowXamlIsland")) {
        return true;
    }
    if (!EqualsClassName(cls, L"Shell_TrayWnd") &&
        !EqualsClassName(cls, L"Shell_SecondaryTrayWnd")) {
        return false;
    }
    // In IconOnly mode, caller further checks our live icon rect + Explorer hover anchor.
    if (mode_ != 2) {
        return true;
    }
    // In TrayArea mode, match original Shell/Tray.cs OverNotificationArea:
    // restrict to TrayNotifyWnd / NotifyContainerOverflowWindow so taskbar app buttons don't trigger tray wheel.
    HWND notify = ::FindWindowExW(hwnd, nullptr, L"TrayNotifyWnd", nullptr);
    RECT region{};
    if (notify != nullptr && ::GetWindowRect(notify, &region) != FALSE && ::PtInRect(&region, pt) != FALSE) {
        return true;
    }
    HWND overflow = ::FindWindowExW(hwnd, nullptr, L"NotifyContainerOverflowWindow", nullptr);
    if (overflow != nullptr && ::GetWindowRect(overflow, &region) != FALSE && ::PtInRect(&region, pt) != FALSE) {
        return true;
    }
    return false;
}

bool TrayWheelHook::TryGetCachedIconRect(RECT& out_rect) noexcept {
    const ULONGLONG now = ::GetTickCount64();
    if (icon_rect_valid_ && (now - icon_rect_tick_) < kIconRectCacheMs) {
        out_rect = cached_icon_rect_;
        return true;
    }

    RECT rc{};
    if (icon_id_.cbSize == sizeof(NOTIFYICONIDENTIFIER) &&
        icon_id_.hWnd != nullptr &&
        SUCCEEDED(::Shell_NotifyIconGetRect(&icon_id_, &rc)) &&
        rc.right > rc.left && rc.bottom > rc.top) {
        cached_icon_rect_ = rc;
        icon_rect_valid_  = true;
        icon_rect_tick_   = now;
        out_rect          = rc;
        return true;
    }

    icon_rect_valid_ = false;
    icon_rect_tick_  = now;
    return false;
}

bool TrayWheelHook::IsPointOverTrayTarget(POINT pt) noexcept {
    if (!IsOverTaskbarOrOverflowWindow(pt)) {
        return false;
    }

    if (mode_ == 2) {
        // TrayArea mode: any taskbar / overflow tray area
        return true;
    }

    // IconOnly mode: check cached Shell_NotifyIconGetRect (30s TTL) + Explorer hover anchor fallback
    RECT rc{};
    if (TryGetCachedIconRect(rc)) {
        RECT expanded{
            rc.left - kIconHitPadPx,
            rc.top - kIconHitPadPx,
            rc.right + kIconHitPadPx,
            rc.bottom + kIconHitPadPx
        };
        if (::PtInRect(&expanded, pt) != FALSE) {
            return true;
        }
    }

    if (hover_valid_) {
        const ULONGLONG now = ::GetTickCount64();
        if ((now - hover_tick_) <= kHoverAnchorTtlMs) {
            const LONG dx = pt.x - hover_anchor_.x;
            const LONG dy = pt.y - hover_anchor_.y;
            if (dx >= -kHoverHitRadiusPx && dx <= kHoverHitRadiusPx &&
                dy >= -kHoverHitRadiusPx && dy <= kHoverHitRadiusPx) {
                return true;
            }
        } else {
            hover_valid_ = false;
        }
    }

    return false;
}

} // namespace sr::ui
