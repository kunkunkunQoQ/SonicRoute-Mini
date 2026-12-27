#include "views/panel_window_base.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>

namespace sr::ui {

namespace {

bool ClientAreaAnimationsEnabled() noexcept {
    BOOL enabled = TRUE;
    if (::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) != FALSE) {
        return enabled != FALSE;
    }
    return true;
}

} // namespace

int64_t PanelWindowBase::QueryQpcNow() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double PanelWindowBase::QueryQpcFreqMs() noexcept {
    static double s_freq_ms = 0.0;
    if (s_freq_ms <= 0.0) {
        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        s_freq_ms = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;
    }
    return s_freq_ms;
}

float PanelWindowBase::StepFrameDeltaSec(int64_t& last_qpc) noexcept {
    const int64_t now = QueryQpcNow();
    if (last_qpc <= 0 || now <= last_qpc) {
        last_qpc = now;
        return 0.0f;
    }
    const double ms = static_cast<double>(now - last_qpc) / QueryQpcFreqMs();
    last_qpc = now;
    if (ms < 0.25) {
        return 0.0f;
    }
    return std::clamp(static_cast<float>(ms * 0.001), 0.0005f, 0.1f);
}

int PanelWindowBase::DipToPx(float dip) const noexcept {
    return std::max(1, static_cast<int>(std::lround(dip * dpi_ / 96.0f)));
}

HCURSOR PanelWindowBase::ResolveCursor(float /*x_dip*/, float /*y_dip*/) const noexcept {
    return ::LoadCursorW(nullptr, IDC_ARROW);
}

bool PanelWindowBase::EnsureCreated(
    HINSTANCE          hinst,
    HWND               tray_host_hwnd,
    UINT               dismiss_msg,
    const wchar_t*     class_name,
    GpuContext&        gpu,
    bool               dark_mode,
    BackdropPreference backdrop_pref,
    bool               high_contrast,
    int                opacity_percent) noexcept {
    tray_host_hwnd_ = tray_host_hwnd;
    dismiss_msg_    = dismiss_msg;
    gpu_            = &gpu;

    if (hwnd_ == nullptr) {
        constexpr WORD kAppIconResId = 101u;
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = &WndProcStatic;
        wc.hInstance     = hinst;
        wc.hIcon         = static_cast<HICON>(::LoadImageW(hinst, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
        wc.hIconSm       = static_cast<HICON>(::LoadImageW(hinst, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        wc.hCursor       = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = class_name;
        if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }

        hwnd_ = ::CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            class_name,
            L"",
            WS_POPUP | WS_CLIPCHILDREN,
            0,
            0,
            width_px_,
            height_px_,
            nullptr,
            nullptr,
            hinst,
            this);
        if (hwnd_ == nullptr) {
            return false;
        }

        const UINT win_dpi = ::GetDpiForWindow(hwnd_);
        dpi_ = (win_dpi > 0u) ? static_cast<float>(win_dpi) : 96.0f;
    }

    ApplyThemeBackdrop(dark_mode, backdrop_pref, high_contrast, opacity_percent);
    return EnsureSurface(gpu);
}

bool PanelWindowBase::EnsureSurface(GpuContext& gpu) noexcept {
    gpu_ = &gpu;
    if (hwnd_ == nullptr || !gpu.IsReady()) {
        return false;
    }
    if (surface_.IsReady()) {
        return true;
    }
    dirty_ = true;
    return surface_.Initialize(
        gpu,
        hwnd_,
        static_cast<uint32_t>(std::max(1, width_px_)),
        static_cast<uint32_t>(std::max(1, height_px_)),
        dpi_);
}

void PanelWindowBase::ApplyThemeBackdrop(
    bool               dark_mode,
    BackdropPreference backdrop_pref,
    bool               high_contrast,
    int                opacity_percent) noexcept {
    if (hwnd_ != nullptr) {
        backdrop_ = ApplyWindowBackdrop(hwnd_, backdrop_pref, dark_mode, high_contrast, opacity_percent, PreferShadowFreeCorners());
        dirty_    = true;
    }
}

RECT PanelWindowBase::RestingScreenRect() const noexcept {
    if (entrance_anim_.active) {
        return RECT{
            entrance_anim_.target_x,
            entrance_anim_.target_y,
            entrance_anim_.target_x + width_px_,
            entrance_anim_.target_y + height_px_
        };
    }
    RECT rc{};
    if (hwnd_ != nullptr) {
        ::GetWindowRect(hwnd_, &rc);
    }
    return rc;
}

void PanelWindowBase::CancelEntranceAnimation() noexcept {
    if (!entrance_anim_.active) {
        return;
    }
    entrance_anim_.active = false;
    if (gpu_ != nullptr && surface_.IsReady()) {
        surface_.SetVisualPresentation(gpu_->DCompDevice(), 1.0f, 1.0f, entrance_anim_.pivot_x, entrance_anim_.pivot_y);
    }
}

void PanelWindowBase::ShowAt(int x_px, int y_px, int w_px, int h_px, bool activate) noexcept {
    if (hwnd_ == nullptr || gpu_ == nullptr) {
        return;
    }

    CancelEntranceAnimation();

    width_px_  = std::max(1, w_px);
    height_px_ = std::max(1, h_px);

    // Position BEFORE showing so DPI matches target monitor
    ::SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        x_px,
        y_px,
        width_px_,
        height_px_,
        SWP_NOACTIVATE | (visible_ ? 0u : SWP_HIDEWINDOW));

    const UINT win_dpi = ::GetDpiForWindow(hwnd_);
    if (win_dpi > 0u) {
        dpi_ = static_cast<float>(win_dpi);
    }

    if (!surface_.IsReady()) {
        (void)EnsureSurface(*gpu_);
    } else {
        (void)surface_.Resize(static_cast<uint32_t>(width_px_), static_cast<uint32_t>(height_px_), dpi_);
    }

    // Render-Before-Show: present one complete frame while hidden -> zero white/black flash!
    dirty_ = true;
    if (RenderIfNeeded(true, false) != PresentResult::Ok) return;

    visible_ = true;
    ::ShowWindow(hwnd_, activate ? SW_SHOW : SW_SHOWNA);
    if (activate) {
        ::SetForegroundWindow(hwnd_);
    }
}

void PanelWindowBase::ShowAnimated(
    int   x_px,
    int   y_px,
    int   w_px,
    int   h_px,
    float slide_dx_dip,
    float slide_dy_dip,
    float duration_ms,
    bool  activate) noexcept {
    if (hwnd_ == nullptr || gpu_ == nullptr) {
        return;
    }

    if (visible_ || duration_ms <= 1.0f || !ClientAreaAnimationsEnabled() ||
        (std::fabs(slide_dx_dip) < 0.5f && std::fabs(slide_dy_dip) < 0.5f)) {
        ShowAt(x_px, y_px, w_px, h_px, activate);
        return;
    }

    width_px_  = std::max(1, w_px);
    height_px_ = std::max(1, h_px);

    // First position at target while hidden to query exact target monitor DPI
    ::SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        x_px,
        y_px,
        width_px_,
        height_px_,
        SWP_NOACTIVATE | SWP_HIDEWINDOW);

    const UINT win_dpi = ::GetDpiForWindow(hwnd_);
    if (win_dpi > 0u) {
        dpi_ = static_cast<float>(win_dpi);
    }

    const float scale   = dpi_ / 96.0f;
    const int   dx_px   = static_cast<int>(std::lround(slide_dx_dip * scale));
    const int   dy_px   = static_cast<int>(std::lround(slide_dy_dip * scale));
    const int   start_x = x_px + dx_px;
    const int   start_y = y_px + dy_px;

    ::SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        start_x,
        start_y,
        width_px_,
        height_px_,
        SWP_NOACTIVATE | SWP_HIDEWINDOW);

    if (!surface_.IsReady()) {
        (void)EnsureSurface(*gpu_);
    } else {
        (void)surface_.Resize(static_cast<uint32_t>(width_px_), static_cast<uint32_t>(height_px_), dpi_);
    }

    // Choose natural origin pivot along travel direction (subtle Fluent blossom from anchor edge)
    const float pivot_x = (dx_px > 0) ? (static_cast<float>(width_px_) * 0.85f)
                        : ((dx_px < 0) ? (static_cast<float>(width_px_) * 0.15f)
                                       : (static_cast<float>(width_px_) * 0.5f));
    const float pivot_y = (dy_px > 0) ? (static_cast<float>(height_px_) * 0.85f)
                        : ((dy_px < 0) ? (static_cast<float>(height_px_) * 0.15f)
                                       : (static_cast<float>(height_px_) * 0.5f));

    // Render full crisp frame at start presentation state BEFORE showing -> zero flash!
    dirty_ = true;
    surface_.SetVisualPresentation(gpu_->DCompDevice(), 0.08f, 0.978f, pivot_x, pivot_y);
    if (RenderIfNeeded(true, false) != PresentResult::Ok) return;

    entrance_anim_.active      = true;
    entrance_anim_.start_qpc   = QueryQpcNow();
    entrance_anim_.duration_ms = static_cast<double>(duration_ms);
    entrance_anim_.target_x    = x_px;
    entrance_anim_.target_y    = y_px;
    entrance_anim_.start_dx    = dx_px;
    entrance_anim_.start_dy    = dy_px;
    entrance_anim_.last_x      = start_x;
    entrance_anim_.last_y      = start_y;
    entrance_anim_.pivot_x     = pivot_x;
    entrance_anim_.pivot_y     = pivot_y;

    visible_ = true;
    ::ShowWindow(hwnd_, activate ? SW_SHOW : SW_SHOWNA);
    if (activate) {
        ::SetForegroundWindow(hwnd_);
    }
}

bool PanelWindowBase::StepEntranceAnimation() noexcept {
    if (!entrance_anim_.active) {
        return false;
    }
    if (!visible_ || hwnd_ == nullptr || gpu_ == nullptr) {
        CancelEntranceAnimation();
        return false;
    }

    const double elapsed_ms = static_cast<double>(QueryQpcNow() - entrance_anim_.start_qpc) / QueryQpcFreqMs();
    const double t = std::clamp(elapsed_ms / std::max(1.0, entrance_anim_.duration_ms), 0.0, 1.0);

    // Quartic ease-out (1 - (1-t)^4): snappy Fluent lift-off with velvety settle
    const double inv = 1.0 - t;
    const double ease = 1.0 - inv * inv * inv * inv;

    const int cur_x = (t >= 1.0)
        ? entrance_anim_.target_x
        : (entrance_anim_.target_x + static_cast<int>(std::lround(static_cast<double>(entrance_anim_.start_dx) * (1.0 - ease))));
    const int cur_y = (t >= 1.0)
        ? entrance_anim_.target_y
        : (entrance_anim_.target_y + static_cast<int>(std::lround(static_cast<double>(entrance_anim_.start_dy) * (1.0 - ease))));

    if (cur_x != entrance_anim_.last_x || cur_y != entrance_anim_.last_y) {
        ::SetWindowPos(
            hwnd_,
            nullptr,
            cur_x,
            cur_y,
            0,
            0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
        entrance_anim_.last_x = cur_x;
        entrance_anim_.last_y = cur_y;
    }

    if (t >= 1.0) {
        surface_.SetVisualPresentation(gpu_->DCompDevice(), 1.0f, 1.0f, entrance_anim_.pivot_x, entrance_anim_.pivot_y);
        entrance_anim_.active = false;
        return false;
    }

    // Content fades in slightly faster than travel finishes so text is crisp early
    const double op_t   = std::clamp(t * 1.45, 0.0, 1.0);
    const double op_inv = 1.0 - op_t;
    const float  op     = static_cast<float>(0.08 + 0.92 * (1.0 - op_inv * op_inv * op_inv));
    const float  sc     = 0.978f + 0.022f * static_cast<float>(ease);

    surface_.SetVisualPresentation(gpu_->DCompDevice(), op, sc, entrance_anim_.pivot_x, entrance_anim_.pivot_y);
    return true;
}

void PanelWindowBase::MoveResize(int x_px, int y_px, int w_px, int h_px) noexcept {
    if (hwnd_ == nullptr) return;
    CancelEntranceAnimation();
    width_px_  = std::max(1, w_px);
    height_px_ = std::max(1, h_px);

    ::SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        x_px,
        y_px,
        width_px_,
        height_px_,
        SWP_NOACTIVATE | SWP_NOZORDER);

    const UINT win_dpi = ::GetDpiForWindow(hwnd_);
    if (win_dpi > 0u) {
        dpi_ = static_cast<float>(win_dpi);
    }

    if (surface_.IsReady()) {
        (void)surface_.Resize(static_cast<uint32_t>(width_px_), static_cast<uint32_t>(height_px_), dpi_);
    }
    dirty_ = true;
}

void PanelWindowBase::HidePanel() noexcept {
    CancelEntranceAnimation();
    if (hwnd_ != nullptr && visible_) {
        if (::GetCapture() == hwnd_) {
            ::ReleaseCapture();
        }
        ::ShowWindow(hwnd_, SW_HIDE);
    }
    visible_        = false;
    tracking_mouse_ = false;
    last_mouse_x_   = -1.0f;
    last_mouse_y_   = -1.0f;
    OnHidePanel();
}

void PanelWindowBase::ReleaseSurface(GpuContext* gpu) noexcept {
    entrance_anim_.active = false;
    surface_.Destroy(gpu ? gpu->DCompDevice() : (gpu_ ? gpu_->DCompDevice() : nullptr));
    gpu_ = nullptr;
    dirty_ = false;
}

void PanelWindowBase::DestroyPanelWindow(GpuContext* gpu) noexcept {
    HidePanel();
    ReleaseSurface(gpu);
    if (hwnd_ != nullptr) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    gpu_ = nullptr;
}

PresentResult PanelWindowBase::RenderIfNeeded(bool force, bool sync_vblank) noexcept {
    if (!force && !dirty_ && !NeedsAnimation()) {
        return PresentResult::Ok;
    }
    // A failed ResizeBuffers invalidates the old bitmap. Rebind once and use
    // normal device recovery on failure instead of leaving a zero-timeout loop.
    dirty_ = false;
    if (!gpu_) return PresentResult::Failed;
    if (!gpu_->IsReady() || (!surface_.IsReady() && !EnsureSurface(*gpu_))) {
        dirty_ = false;
        OnDeviceLostDetected();
        return PresentResult::Failed;
    }

    if (surface_.BeginFrame(0.0f, 0.0f, 0.0f, 0.0f) == nullptr) {
        return PresentResult::Failed;
    }

    dirty_ = false;
    OnRender(surface_, *gpu_);

    const PresentResult res = surface_.EndAndPresent(sync_vblank);
    if (res == PresentResult::DeviceLost) {
        dirty_ = true;
        OnDeviceLostDetected();
    }
    return res;
}

LRESULT CALLBACK PanelWindowBase::WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    PanelWindowBase* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<PanelWindowBase*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<PanelWindowBase*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->WndProc(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PanelWindowBase::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    bool    custom_handled = false;
    LRESULT custom_result  = 0;
    OnCustomMessage(msg, wParam, lParam, custom_handled, custom_result);
    if (custom_handled) {
        return custom_result;
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        ::BeginPaint(hwnd, &ps);
        ::EndPaint(hwnd, &ps);
        if (visible_) {
            (void)RenderIfNeeded(true, false);
        }
        return 0;
    }

    case WM_DPICHANGED: {
        const float next_dpi = static_cast<float>(HIWORD(wParam));
        if (next_dpi > 0.0f) {
            dpi_ = next_dpi;
        }
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested != nullptr) {
            MoveResize(
                suggested->left,
                suggested->top,
                suggested->right - suggested->left,
                suggested->bottom - suggested->top);
        }
        OnDpiChanged(dpi_);
        if (visible_) {
            (void)RenderIfNeeded(true, false);
        }
        return 0;
    }

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && visible_ && tray_host_hwnd_ != nullptr && dismiss_msg_ != 0) {
            (void)::PostMessageW(tray_host_hwnd_, dismiss_msg_, 0, 0);
        }
        return 0;

    case WM_MOUSEMOVE: {
        if (!tracking_mouse_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize    = sizeof(tme);
            tme.dwFlags   = TME_LEAVE;
            tme.hwndTrack = hwnd;
            ::TrackMouseEvent(&tme);
            tracking_mouse_ = true;
        }
        last_mouse_x_ = PxToDip(GET_X_LPARAM(lParam));
        last_mouse_y_ = PxToDip(GET_Y_LPARAM(lParam));
        OnPointerMove(last_mouse_x_, last_mouse_y_, wParam);
        return 0;
    }

    case WM_MOUSELEAVE:
        tracking_mouse_ = false;
        last_mouse_x_   = -1.0f;
        last_mouse_y_   = -1.0f;
        OnPointerLeave();
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            HCURSOR cur = ResolveCursor(last_mouse_x_, last_mouse_y_);
            if (cur != nullptr) {
                ::SetCursor(cur);
                return TRUE;
            }
        }
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_CAPTURECHANGED:
        OnCaptureLost();
        return 0;

    case WM_LBUTTONDOWN:
        last_mouse_x_ = PxToDip(GET_X_LPARAM(lParam));
        last_mouse_y_ = PxToDip(GET_Y_LPARAM(lParam));
        OnLButtonDown(last_mouse_x_, last_mouse_y_, wParam);
        return 0;

    case WM_LBUTTONUP:
        last_mouse_x_ = PxToDip(GET_X_LPARAM(lParam));
        last_mouse_y_ = PxToDip(GET_Y_LPARAM(lParam));
        OnLButtonUp(last_mouse_x_, last_mouse_y_, wParam);
        return 0;

    case WM_RBUTTONUP:
        last_mouse_x_ = PxToDip(GET_X_LPARAM(lParam));
        last_mouse_y_ = PxToDip(GET_Y_LPARAM(lParam));
        OnRButtonUp(last_mouse_x_, last_mouse_y_, wParam);
        return 0;

    case WM_MOUSEWHEEL: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ::ScreenToClient(hwnd, &pt);
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        OnMouseWheel(PxToDip(pt.x), PxToDip(pt.y), delta, GET_KEYSTATE_WPARAM(wParam));
        return 0;
    }

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            OnEscapePressed();
        } else {
            OnKeyDown(wParam, lParam);
        }
        return 0;

    case WM_SYSKEYDOWN:
        OnSysKeyDown(wParam, lParam);
        return 0;

    case WM_SYSCHAR: {
        bool handled = false;
        OnSysChar(wParam, lParam, handled);
        if (handled) {
            return 0;
        }
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    default:
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace sr::ui
