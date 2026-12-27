#include "views/popup_overlays.hpp"

#include "sr_platform/i18n.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sr::ui {

namespace {

constexpr wchar_t kComboPopupClass[]     = L"SonicRouteMini_ComboPopup";
constexpr wchar_t kPresetPopupClass[]    = L"SonicRouteMini_PresetPopup";
constexpr wchar_t kInlineEditHostClass[] = L"SonicRouteMini_InlineEditHost";
constexpr UINT    kMsgCommitClose        = WM_APP + 51;

COLORREF UiColorToColorRef(UiColor c) noexcept {
    const auto r = static_cast<BYTE>(std::clamp(std::lround(c.r * 255.0f), 0L, 255L));
    const auto g = static_cast<BYTE>(std::clamp(std::lround(c.g * 255.0f), 0L, 255L));
    const auto b = static_cast<BYTE>(std::clamp(std::lround(c.b * 255.0f), 0L, 255L));
    return RGB(r, g, b);
}

// Verbatim ComboPopupWindow.cs constants
constexpr float kComboItemH  = 39.0f;
constexpr float kComboPad    = 1.0f;
constexpr float kComboMaxH   = 320.0f;
constexpr float kComboRowIn  = 4.0f;

// Verbatim PopupMenuWindow.cs constants
constexpr float kMenuPad     = 5.0f;
constexpr float kMenuItemH   = 30.0f;

RECT ClampToMonitorWorkArea(POINT ref_pt, int x, int y, int w, int h) noexcept {
    HMONITOR mon = ::MonitorFromPoint(ref_pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{ 0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN) };
    if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
        work = mi.rcWork;
    }
    if (x + w > work.right)  x = work.right - w;
    if (x < work.left)       x = work.left;
    if (y + h > work.bottom) y = work.bottom - h;
    if (y < work.top)        y = work.top;
    return RECT{ x, y, x + w, y + h };
}

} // namespace

// ==================== ComboPopupWindow ====================

void ComboPopupWindow::ShowMenu(
    HINSTANCE                    hinst,
    HWND                         tray_host_hwnd,
    UINT                         dismiss_msg,
    GpuContext&                  gpu,
    const ThemePalette&          pal,
    BackdropPreference           /*backdrop_pref*/,
    RECT                         anchor_screen_px,
    float                        width_dip,
    std::vector<PopupChoiceItem> items,
    ComboSelectFn                on_select,
    ComboClosedFn                on_closed,
    void*                        cb_ctx,
    void (*on_device_lost)(void* ctx)) {
    pal_            = pal;
    items_          = std::move(items);
    on_select_      = on_select;
    on_closed_      = on_closed;
    cb_ctx_         = cb_ctx;
    on_device_lost_ = on_device_lost;
    hover_idx_      = -1;
    focused_idx_    = -1;
    pressed_idx_    = -1;
    scroll_y_       = 0.0f;

    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].selected) {
            focused_idx_ = static_cast<int>(i);
            break;
        }
    }

    // ComboPopupWindow uses crisp solid SurfaceBg card just like original ComboPopupWindow.cs
    if (!EnsureCreated(hinst, tray_host_hwnd, dismiss_msg, kComboPopupClass, gpu, pal.dark, BackdropPreference::Solid, pal.high_contrast, 100)) {
        return;
    }

    POINT ref_pt{ anchor_screen_px.left, anchor_screen_px.bottom };
    HMONITOR mon = ::MonitorFromPoint(ref_pt, MONITOR_DEFAULTTONEAREST);
    float dpi = 96.0f;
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
                dpi = static_cast<float>(dx);
            }
        }
    }
    if (dpi <= 0.0f) {
        const UINT mon_dpi = ::GetDpiForWindow(hwnd_);
        dpi = (mon_dpi > 0u) ? static_cast<float>(mon_dpi) : 96.0f;
    }
    dpi_ = dpi;

    content_h_ = static_cast<float>(items_.size()) * kComboItemH;
    const float popup_h_dip = std::clamp(content_h_ + kComboPad * 2.0f, 40.0f, kComboMaxH);
    const int w_px = std::max(140, static_cast<int>(std::lround(width_dip * dpi / 96.0f)));
    const int h_px = std::max(40, static_cast<int>(std::lround(popup_h_dip * dpi / 96.0f)));

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{ 0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN) };
    if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
        work = mi.rcWork;
    }

    const int gap_px = std::max(3, static_cast<int>(std::lround(4.0f * dpi / 96.0f)));
    const int below  = std::max(0, static_cast<int>(work.bottom - anchor_screen_px.bottom - gap_px));
    const int above  = std::max(0, static_cast<int>(anchor_screen_px.top - gap_px - work.top));
    const bool open_above = (h_px > below && above > below);
    const int final_h = std::clamp(h_px, 40, std::max(40, open_above ? above : below));

    const int x_px = anchor_screen_px.left;
    const int y_px = open_above ? (anchor_screen_px.top - gap_px - final_h) : (anchor_screen_px.bottom + gap_px);
    const RECT clamped = ClampToMonitorWorkArea(ref_pt, x_px, y_px, w_px, final_h);

    if (focused_idx_ >= 0) {
        scroll_y_ = static_cast<float>(focused_idx_) * kComboItemH;
        const float max_s = std::max(0.0f, content_h_ - (static_cast<float>(final_h) * 96.0f / dpi - kComboPad * 2.0f));
        scroll_y_ = std::clamp(scroll_y_, 0.0f, max_s);
    }

    ShowAt(clamped.left, clamped.top, w_px, final_h, true);
}

void ComboPopupWindow::EnsureItemVisible(int idx) noexcept {
    if (idx < 0 || static_cast<size_t>(idx) >= items_.size()) return;
    const float view_h = std::max(1.0f, HeightDip() - kComboPad * 2.0f);
    const float top    = static_cast<float>(idx) * kComboItemH;
    const float bot    = top + kComboItemH;
    if (top < scroll_y_ + 4.0f) scroll_y_ = std::max(0.0f, top - 4.0f);
    else if (bot > scroll_y_ + view_h - 4.0f) scroll_y_ = std::min(std::max(0.0f, content_h_ - view_h), bot - view_h + 4.0f);
}

void ComboPopupWindow::OnRender(PanelSurface& surf, GpuContext& gpu) noexcept {
    hits_.Clear();
    const float w = WidthDip();
    const float h = HeightDip();

    // Verbatim ComboPopupWindow.cs frame: r=9, SurfaceBg fill + 1px Border stroke
    const float outer_r = backdrop_.rounded_by_dwm ? 0.0f : 9.0f;
    DrawRoundedSurface(surf, RectF{ 0.5f, 0.5f, w - 1.0f, h - 1.0f }, outer_r, pal_.surface_bg, pal_.border, 1.0f);

    ID2D1DeviceContext* ctx = surf.Context();
    if (!ctx) return;

    const RectF view{ kComboPad, kComboPad, std::max(1.0f, w - kComboPad * 2.0f), std::max(1.0f, h - kComboPad * 2.0f) };
    const float max_s = std::max(0.0f, content_h_ - view.h);
    scroll_y_ = std::clamp(scroll_y_, 0.0f, max_s);

    const float item_w = view.w;
    ctx->PushAxisAlignedClip(view.ToD2D(), D2D1_ANTIALIAS_MODE_ALIASED);
    hits_.PushClip(view);

    for (size_t i = 0; i < items_.size(); ++i) {
        const float iy = view.y + static_cast<float>(i) * kComboItemH - scroll_y_;
        if (iy + kComboItemH < view.y || iy > view.Bottom()) continue;

        const RectF row{ view.x, iy, item_w, kComboItemH };
        const RectF inner = row.Inset(kComboRowIn, kComboRowIn);
        const auto& item  = items_[i];
        const bool  hot   = (static_cast<int>(i) == hover_idx_) || (static_cast<int>(i) == focused_idx_);
        const bool  lit   = (item.selected || hot) && !item.disabled;

        if (!item.disabled) {
            hits_.Add(row, HitKind::PopupItem, static_cast<uint32_t>(i));
        }

        // Exact original ComboPopupWindow.cs: Accent fill + OnAccent ink on selected or hovered!
        if (lit) {
            DrawRoundedSurface(surf, inner, 7.0f, pal_.accent);
        }

        const UiColor ink = item.disabled ? pal_.text_secondary : (lit ? pal_.on_accent : pal_.text_primary);
        const RectF ico_rc{ inner.x + 10.0f, inner.CenterY() - 7.0f, 14.0f, 14.0f };
        DrawVectorIcon(surf, gpu, ico_rc, IconGlyph::Headphones, ink, 1.8f);

        const RectF lbl_rc{ inner.x + 30.0f, inner.y, std::max(1.0f, inner.w - 40.0f), inner.h };
        DrawTextEllipsis(surf, gpu, lbl_rc, item.label, ink, 13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    }

    hits_.PopClip();
    ctx->PopAxisAlignedClip();

    if (max_s > 0.5f) {
        DrawScrollbar(surf, pal_, RectF{ w - 9.0f, view.y + 3.0f, 7.0f, view.h - 6.0f }, content_h_, view.h, scroll_y_, false, false);
    }
}

void ComboPopupWindow::OnPointerMove(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    const HitItem* h = hits_.HitTest(x_dip, y_dip);
    const int next = (h && h->kind == HitKind::PopupItem) ? static_cast<int>(h->id) : -1;
    if (next != hover_idx_) {
        hover_idx_ = next;
        if (next >= 0) focused_idx_ = next;
        InvalidateRender();
    }
}

void ComboPopupWindow::OnPointerLeave() noexcept {
    if (hover_idx_ != -1) {
        hover_idx_ = -1;
        InvalidateRender();
    }
}

void ComboPopupWindow::OnLButtonDown(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    const HitItem* h = hits_.HitTest(x_dip, y_dip);
    pressed_idx_ = (h && h->kind == HitKind::PopupItem) ? static_cast<int>(h->id) : -1;
}

void ComboPopupWindow::OnLButtonUp(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    const int pressed = pressed_idx_;
    pressed_idx_ = -1;
    const HitItem* h = hits_.HitTest(x_dip, y_dip);
    if (h && h->kind == HitKind::PopupItem && h->id < items_.size() &&
        (pressed < 0 || static_cast<int>(h->id) == pressed)) {
        const size_t idx = h->id;
        const std::wstring id = items_[idx].id;
        HidePanel();
        if (on_select_) {
            on_select_(cb_ctx_, idx, id);
        }
    }
}

void ComboPopupWindow::OnEscapePressed() noexcept {
    HidePanel();
    if (on_closed_) {
        on_closed_(cb_ctx_);
    }
}

void ComboPopupWindow::OnMouseWheel(float /*x_dip*/, float /*y_dip*/, int delta, WPARAM /*keys*/) noexcept {
    const float max_scroll = std::max(0.0f, content_h_ - (HeightDip() - kComboPad * 2.0f));
    if (max_scroll <= 0.0f) return;
    scroll_y_ = std::clamp(scroll_y_ - static_cast<float>(delta) * 0.40f, 0.0f, max_scroll);
    InvalidateRender();
}

void ComboPopupWindow::OnKeyDown(WPARAM vk, LPARAM /*lparam*/) noexcept {
    if (items_.empty()) return;
    const int n = static_cast<int>(items_.size());
    auto find_enabled = [&](int start, int dir) noexcept -> int {
        for (int step = 0; step < n; ++step) {
            const int cand = (start + dir * step + n * 2) % n;
            if (!items_[static_cast<size_t>(cand)].disabled) return cand;
        }
        return -1;
    };

    int next = focused_idx_;
    if (vk == VK_DOWN) {
        next = find_enabled((focused_idx_ < 0) ? 0 : ((focused_idx_ + 1) % n), +1);
    } else if (vk == VK_UP) {
        next = find_enabled((focused_idx_ <= 0) ? (n - 1) : (focused_idx_ - 1), -1);
    } else if (vk == VK_HOME) {
        next = find_enabled(0, +1);
    } else if (vk == VK_END) {
        next = find_enabled(n - 1, -1);
    } else if (vk == VK_PRIOR) {
        next = find_enabled(std::max(0, (focused_idx_ < 0 ? 0 : focused_idx_) - 6), -1);
    } else if (vk == VK_NEXT) {
        next = find_enabled(std::min(n - 1, (focused_idx_ < 0 ? 0 : focused_idx_) + 6), +1);
    } else if ((vk == VK_RETURN || vk == VK_SPACE) && focused_idx_ >= 0 && focused_idx_ < n) {
        const size_t idx = static_cast<size_t>(focused_idx_);
        if (items_[idx].disabled) return;
        const std::wstring id = items_[idx].id;
        HidePanel();
        if (on_select_) on_select_(cb_ctx_, idx, id);
        return;
    } else {
        return;
    }

    if (next < 0) return;
    focused_idx_ = next;
    hover_idx_   = next;
    EnsureItemVisible(next);
    InvalidateRender();
}

void ComboPopupWindow::OnDeviceLostDetected() noexcept {
    if (on_device_lost_) on_device_lost_(cb_ctx_);
}

// ==================== VolumePresetPopupWindow ====================

void VolumePresetPopupWindow::ShowPresets(
    HINSTANCE            hinst,
    HWND                 tray_host_hwnd,
    UINT                 dismiss_msg,
    GpuContext&          gpu,
    const ThemePalette&  pal,
    BackdropPreference   /*backdrop_pref*/,
    POINT                screen_pt,
    float                current_scalar,
    bool                 current_muted,
    VolumePresetSelectFn on_select,
    VolumePresetClosedFn on_closed,
    void*                cb_ctx,
    void (*on_device_lost)(void* ctx)) {
    pal_            = pal;
    current_scalar_ = current_scalar;
    current_muted_  = current_muted;
    on_select_      = on_select;
    on_closed_      = on_closed;
    cb_ctx_         = cb_ctx;
    on_device_lost_ = on_device_lost;
    hover_idx_      = -1;
    focused_idx_    = -1;
    pressed_idx_    = -1;

    if (!EnsureCreated(hinst, tray_host_hwnd, dismiss_msg, kPresetPopupClass, gpu, pal.dark, BackdropPreference::Solid, pal.high_contrast, 100)) {
        return;
    }

    float mon_dpi_f = 96.0f;
    if (HMONITOR mon = ::MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST)) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        HMODULE shcore = ::GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (shcore != nullptr) {
            auto fn = reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(shcore, "GetDpiForMonitor"));
            UINT dx = 96, dy = 96;
            if (fn != nullptr && SUCCEEDED(fn(mon, 0, &dx, &dy)) && dx > 0) {
                mon_dpi_f = static_cast<float>(dx);
            }
        }
    } else {
        const UINT mon_dpi = ::GetDpiForWindow(hwnd_);
        mon_dpi_f = (mon_dpi > 0u) ? static_cast<float>(mon_dpi) : 96.0f;
    }
    dpi_ = mon_dpi_f;

    // Exact PopupMenuWindow.cs dimensions: min width 140 DIP, 4 presets + separator + mute item
    const float h_dip = kMenuPad * 2.0f + 5.0f * kMenuItemH + 9.0f;
    const int w_px = DipToPx(140.0f);
    const int h_px = DipToPx(h_dip);
    const RECT clamped = ClampToMonitorWorkArea(screen_pt, screen_pt.x + 2, screen_pt.y + 2, w_px, h_px);
    ShowAt(clamped.left, clamped.top, w_px, h_px, true);
}

void VolumePresetPopupWindow::OnRender(PanelSurface& surf, GpuContext& gpu) noexcept {
    hits_.Clear();
    const float w = WidthDip();
    const float h = HeightDip();

    // Verbatim PopupMenuWindow.cs: r=6, SurfaceBg + 1px Border
    const float radius = backdrop_.rounded_by_dwm ? 0.0f : 6.0f;
    DrawRoundedSurface(surf, RectF{ 0.5f, 0.5f, w - 1.0f, h - 1.0f }, radius, pal_.surface_bg, pal_.border, 1.0f);

    // Exact ascending order matching QuickPanelWindow.PresetPercentages = [25, 50, 75, 100]
    static constexpr int kPresets[4] = { 25, 50, 75, 100 };
    const int cur_pct = static_cast<int>(std::lround(current_scalar_ * 100.0f));

    float y = kMenuPad;
    for (int i = 0; i < 4; ++i) {
        const RectF row{ kMenuPad, y, w - kMenuPad * 2.0f, kMenuItemH };
        hits_.Add(row, HitKind::PopupItem, static_cast<uint32_t>(i));

        const bool sel = !current_muted_ && (std::abs(cur_pct - kPresets[i]) <= 2);
        const bool hov = (hover_idx_ == i || focused_idx_ == i);
        if (hov) {
            DrawRoundedSurface(surf, row, 4.0f, pal_.nav_hover);
        }

        wchar_t label[16]{};
        ::swprintf_s(label, L"%d%%", kPresets[i]);
        DrawTextEllipsis(
            surf,
            gpu,
            RectF{ row.x + 10.0f, row.y, std::max(1.0f, row.w - 34.0f), row.h },
            label,
            pal_.text_primary,
            12.5f);

        if (sel) {
            DrawVectorIcon(
                surf,
                gpu,
                RectF{ row.Right() - 22.0f, row.CenterY() - 6.0f, 12.0f, 12.0f },
                IconGlyph::Check,
                pal_.text_primary,
                1.8f);
        }
        y += kMenuItemH;
    }

    // 9 DIP separator matching PopupMenuWindow.cs SepH = 9
    DrawRoundedSurface(surf, RectF{ kMenuPad + 4.0f, y + 4.0f, w - (kMenuPad + 4.0f) * 2.0f, 1.0f }, 0.0f, pal_.border);
    y += 9.0f;

    const RectF mrow{ kMenuPad, y, w - kMenuPad * 2.0f, kMenuItemH };
    hits_.Add(mrow, HitKind::PopupItem, 4u);
    if (hover_idx_ == 4 || focused_idx_ == 4) {
        DrawRoundedSurface(surf, mrow, 4.0f, pal_.nav_hover);
    }
    DrawTextEllipsis(
        surf,
        gpu,
        RectF{ mrow.x + 10.0f, mrow.y, std::max(1.0f, mrow.w - 34.0f), mrow.h },
        sr::platform::Tr(current_muted_ ? sr::platform::StrId::Unmute : sr::platform::StrId::Mute),
        pal_.text_primary,
        12.5f);
    if (current_muted_) {
        DrawVectorIcon(
            surf,
            gpu,
            RectF{ mrow.Right() - 22.0f, mrow.CenterY() - 6.0f, 12.0f, 12.0f },
            IconGlyph::Check,
            pal_.accent,
            1.8f);
    }
}

void VolumePresetPopupWindow::ActivateRow(int idx) noexcept {
    if (idx < 0 || idx > 4) return;
    pressed_idx_ = -1;
    // Restore owner foreground via on_closed_ before/around hiding so Windows does not activate
    // an unrelated background window and trigger WA_INACTIVE auto-dismiss of QuickPanel.
    if (on_closed_) {
        on_closed_(cb_ctx_);
    }
    HidePanel();
    if (on_select_) {
        static constexpr float kVals[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
        if (idx < 4) {
            on_select_(cb_ctx_, kVals[idx], false);
        } else {
            on_select_(cb_ctx_, -1.0f, true);
        }
    }
}

void VolumePresetPopupWindow::OnPointerMove(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    const HitItem* h = hits_.HitTest(x_dip, y_dip);
    const int next = (h && h->kind == HitKind::PopupItem) ? static_cast<int>(h->id) : -1;
    if (next != hover_idx_) {
        hover_idx_ = next;
        if (next >= 0) {
            focused_idx_ = -1;
        }
        InvalidateRender();
    }
}

void VolumePresetPopupWindow::OnPointerLeave() noexcept {
    if (hover_idx_ != -1) {
        hover_idx_ = -1;
        InvalidateRender();
    }
}

void VolumePresetPopupWindow::OnLButtonDown(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    const HitItem* h = hits_.HitTest(x_dip, y_dip);
    pressed_idx_ = (h && h->kind == HitKind::PopupItem) ? static_cast<int>(h->id) : -1;
}

void VolumePresetPopupWindow::OnLButtonUp(float x_dip, float y_dip, WPARAM /*keys*/) noexcept {
    const int prev = pressed_idx_;
    pressed_idx_ = -1;
    const HitItem* h = hits_.HitTest(x_dip, y_dip);
    if (h && h->kind == HitKind::PopupItem && static_cast<int>(h->id) == prev) {
        ActivateRow(static_cast<int>(h->id));
    }
}

void VolumePresetPopupWindow::OnKeyDown(WPARAM vk, LPARAM /*lparam*/) noexcept {
    const int cur = (focused_idx_ >= 0) ? focused_idx_ : hover_idx_;
    if (vk == VK_DOWN) {
        focused_idx_ = (cur < 0) ? 0 : ((cur + 1) % 5);
        InvalidateRender();
    } else if (vk == VK_UP) {
        focused_idx_ = (cur <= 0) ? 4 : (cur - 1);
        InvalidateRender();
    } else if ((vk == VK_RETURN || vk == VK_SPACE) && cur >= 0) {
        ActivateRow(cur);
    }
}

void VolumePresetPopupWindow::OnEscapePressed() noexcept {
    pressed_idx_ = -1;
    if (on_closed_) {
        on_closed_(cb_ctx_);
    }
    HidePanel();
}

void VolumePresetPopupWindow::OnDeviceLostDetected() noexcept {
    if (on_device_lost_) on_device_lost_(cb_ctx_);
}

// ==================== InlineEditOverlay ====================

bool InlineEditOverlay::Begin(
    HWND                parent_hwnd,
    HWND                tray_host_hwnd,
    UINT                dismiss_msg,
    HINSTANCE           hinst,
    RECT                screen_px,
    float               dpi,
    const ThemePalette& pal,
    std::wstring        device_id,
    const std::wstring& initial_text,
    InlineEditCommitFn  on_finish,
    void*               cb_ctx) noexcept {
    if (closing_pending_) {
        Commit();
    } else {
        Cancel();
    }

    if (parent_hwnd == nullptr) {
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &HostWndProc;
    wc.hInstance     = hinst;
    wc.hCursor       = ::LoadCursorW(nullptr, IDC_IBEAM);
    wc.lpszClassName = kInlineEditHostClass;
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    parent_hwnd_     = parent_hwnd;
    tray_host_hwnd_  = tray_host_hwnd;
    dismiss_msg_     = dismiss_msg;
    device_id_       = std::move(device_id);
    on_finish_       = on_finish;
    cb_ctx_          = cb_ctx;
    finishing_       = false;
    closing_pending_ = false;
    ime_composing_   = false;

    const float scale = std::max(0.5f, dpi / 96.0f);
    border_px_ = std::clamp(static_cast<int>(std::lround(1.5f * scale)), 1, 3);
    bg_color_  = UiColorToColorRef(pal.surface_bg);
    fg_color_  = UiColorToColorRef(pal.text_primary);
    bg_brush_     = ::CreateSolidBrush(bg_color_);
    border_brush_ = ::CreateSolidBrush(UiColorToColorRef(pal.accent));

    const int min_h = std::max(24, static_cast<int>(std::lround(26.0f * scale)));
    const int w     = std::max(60, static_cast<int>(screen_px.right - screen_px.left));
    const int h     = std::max(min_h, static_cast<int>(screen_px.bottom - screen_px.top));

    // Owned WS_POPUP host WITHOUT WS_EX_NOREDIRECTIONBITMAP so standard GDI EDIT + Windows IME render crisply above DComp
    host_hwnd_ = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kInlineEditHostClass,
        L"",
        WS_POPUP | WS_CLIPCHILDREN,
        screen_px.left,
        screen_px.top,
        w,
        h,
        parent_hwnd,
        nullptr,
        hinst,
        this);
    if (host_hwnd_ == nullptr) {
        Cancel();
        return false;
    }

    const int font_h = -std::max(11, static_cast<int>(std::lround(12.5f * scale)));
    font_ = ::CreateFontW(
        font_h,
        0,
        0,
        0,
        FW_NORMAL,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE,
        L"Segoe UI");

    int text_h = std::max(14, static_cast<int>(std::lround(17.0f * scale)));
    if (font_ != nullptr) {
        if (HDC hdc = ::GetDC(host_hwnd_)) {
            HGDIOBJ old = ::SelectObject(hdc, font_);
            TEXTMETRICW tm{};
            if (::GetTextMetricsW(hdc, &tm) != FALSE && tm.tmHeight > 0) {
                text_h = tm.tmHeight + 2;
            }
            ::SelectObject(hdc, old);
            ::ReleaseDC(host_hwnd_, hdc);
        }
    }

    const int pad_x  = border_px_ + std::max(4, static_cast<int>(std::lround(5.0f * scale)));
    const int edit_h = std::clamp(text_h, 14, std::max(14, h - border_px_ * 2));
    const int edit_y = std::max(border_px_, (h - edit_h) / 2);
    const int edit_w = std::max(24, w - pad_x * 2);

    edit_hwnd_ = ::CreateWindowExW(
        0,
        L"EDIT",
        initial_text.c_str(),
        WS_CHILD | WS_VISIBLE | ES_LEFT | ES_AUTOHSCROLL,
        pad_x,
        edit_y,
        edit_w,
        edit_h,
        host_hwnd_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(1001)),
        hinst,
        nullptr);
    if (edit_hwnd_ == nullptr) {
        Cancel();
        return false;
    }

    if (font_ != nullptr) {
        ::SendMessageW(edit_hwnd_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    }
    ::SendMessageW(edit_hwnd_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);

    ::SetWindowLongPtrW(edit_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    orig_proc_ = reinterpret_cast<WNDPROC>(
        ::SetWindowLongPtrW(edit_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&EditSubclassProc)));

    ::SendMessageW(edit_hwnd_, EM_SETLIMITTEXT, 64, 0);
    ::ShowWindow(host_hwnd_, SW_SHOW);
    ::SetForegroundWindow(host_hwnd_);
    ::SetFocus(edit_hwnd_);
    ::SendMessageW(edit_hwnd_, EM_SETSEL, 0, -1);
    return true;
}

void InlineEditOverlay::Commit() noexcept { Finish(true, false, false); }
void InlineEditOverlay::Cancel() noexcept { Finish(false, false, false); }

void InlineEditOverlay::ScheduleCommitClose() noexcept {
    if (finishing_ || closing_pending_ || host_hwnd_ == nullptr) {
        return;
    }
    closing_pending_ = true;
    (void)::PostMessageW(host_hwnd_, kMsgCommitClose, 0, 0);
}

void InlineEditOverlay::Finish(bool commit, bool restore_owner_focus, bool post_dismiss_check) noexcept {
    if (finishing_) {
        return;
    }
    if (host_hwnd_ == nullptr && edit_hwnd_ == nullptr && font_ == nullptr && bg_brush_ == nullptr && border_brush_ == nullptr) {
        return;
    }
    finishing_       = true;
    closing_pending_ = false;
    ime_composing_   = false;

    std::wstring text;
    if (commit && edit_hwnd_ != nullptr) {
        const int len = ::GetWindowTextLengthW(edit_hwnd_);
        if (len > 0) {
            text.resize(static_cast<size_t>(len) + 1u);
            const int got = ::GetWindowTextW(edit_hwnd_, text.data(), len + 1);
            text.resize(got > 0 ? static_cast<size_t>(got) : 0u);
        }
    }

    HWND owner      = parent_hwnd_;
    HWND tray_host  = tray_host_hwnd_;
    UINT dismiss_m  = dismiss_msg_;
    HWND h_edit     = edit_hwnd_;
    HWND h_host     = host_hwnd_;
    edit_hwnd_      = nullptr;
    host_hwnd_      = nullptr;
    parent_hwnd_    = nullptr;
    tray_host_hwnd_ = nullptr;
    dismiss_msg_    = 0;

    if (h_edit != nullptr) {
        if (orig_proc_ != nullptr) {
            ::SetWindowLongPtrW(h_edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_proc_));
            orig_proc_ = nullptr;
        }
        ::SetWindowLongPtrW(h_edit, GWLP_USERDATA, 0);
    }

    if (restore_owner_focus && owner != nullptr && ::IsWindowVisible(owner) != FALSE) {
        ::SetForegroundWindow(owner);
        ::SetFocus(owner);
    }

    if (h_host != nullptr) {
        ::SetWindowLongPtrW(h_host, GWLP_USERDATA, 0);
        ::DestroyWindow(h_host);
    }

    if (font_ != nullptr) {
        ::DeleteObject(font_);
        font_ = nullptr;
    }
    if (bg_brush_ != nullptr) {
        ::DeleteObject(bg_brush_);
        bg_brush_ = nullptr;
    }
    if (border_brush_ != nullptr) {
        ::DeleteObject(border_brush_);
        border_brush_ = nullptr;
    }

    std::wstring dev_id = std::move(device_id_);
    auto fn             = on_finish_;
    void* ctx           = cb_ctx_;
    on_finish_          = nullptr;
    cb_ctx_             = nullptr;
    finishing_          = false;

    if (fn != nullptr && !dev_id.empty()) {
        fn(ctx, dev_id, text, commit);
    }

    if (post_dismiss_check && tray_host != nullptr && dismiss_m != 0) {
        (void)::PostMessageW(tray_host, dismiss_m, 0, 0);
    }
}

LRESULT CALLBACK InlineEditOverlay::HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    InlineEditOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<InlineEditOverlay*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<InlineEditOverlay*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self == nullptr) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
    case WM_ERASEBKGND:
        if (self->bg_brush_ != nullptr) {
            RECT rc{};
            if (::GetClientRect(hwnd, &rc) != FALSE) {
                ::FillRect(reinterpret_cast<HDC>(wParam), &rc, self->bg_brush_);
                return 1;
            }
        }
        break;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        if (hdc != nullptr) {
            RECT rc{};
            if (::GetClientRect(hwnd, &rc) != FALSE) {
                if (self->bg_brush_ != nullptr) {
                    ::FillRect(hdc, &rc, self->bg_brush_);
                }
                if (self->border_brush_ != nullptr) {
                    for (int i = 0; i < self->border_px_; ++i) {
                        RECT br = rc;
                        ::InflateRect(&br, -i, -i);
                        ::FrameRect(hdc, &br, self->border_brush_);
                    }
                }
            }
        }
        ::EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        ::SetTextColor(hdc, self->fg_color_);
        ::SetBkColor(hdc, self->bg_color_);
        return reinterpret_cast<LRESULT>(self->bg_brush_);
    }

    case WM_COMMAND:
        if (HIWORD(wParam) == EN_KILLFOCUS) {
            self->ScheduleCommitClose();
            return 0;
        }
        break;

    case kMsgCommitClose:
        if (self->IsActive() && self->closing_pending_) {
            self->Finish(true, false, true);
        }
        return 0;

    default:
        break;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK InlineEditOverlay::EditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    auto* self = reinterpret_cast<InlineEditOverlay*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    WNDPROC orig = self->orig_proc_;

    if (msg == WM_IME_STARTCOMPOSITION) {
        self->ime_composing_ = true;
    } else if (msg == WM_IME_ENDCOMPOSITION) {
        const LRESULT res = orig ? ::CallWindowProcW(orig, hwnd, msg, wParam, lParam) : ::DefWindowProcW(hwnd, msg, wParam, lParam);
        self->ime_composing_ = false;
        return res;
    } else if (msg == WM_CHAR) {
        if (wParam == 1u) { // Ctrl+A
            ::SendMessageW(hwnd, EM_SETSEL, 0, -1);
            return 0;
        }
        if (wParam == L'\r' || wParam == L'\x1b' || wParam == L'\t') {
            return 0; // Suppress single-line EDIT warning beep
        }
    } else if (msg == WM_KEYDOWN && !self->ime_composing_ && wParam != VK_PROCESSKEY) {
        if (wParam == VK_RETURN || wParam == VK_TAB) {
            self->Finish(true, true, false);
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            self->Finish(false, true, false);
            return 0;
        }
    } else if (msg == WM_KILLFOCUS) {
        const LRESULT res = orig ? ::CallWindowProcW(orig, hwnd, msg, wParam, lParam) : ::DefWindowProcW(hwnd, msg, wParam, lParam);
        if (reinterpret_cast<HWND>(wParam) != self->host_hwnd_) {
            self->ScheduleCommitClose();
        }
        return res;
    } else if (msg == WM_MOUSEWHEEL) {
        self->ScheduleCommitClose();
        return 0;
    }

    return orig ? ::CallWindowProcW(orig, hwnd, msg, wParam, lParam) : ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace sr::ui
