#pragma once

#include "sr_platform/win_raii.hpp"

#include <cstdint>

namespace sr::ui {

enum class BackdropPreference : uint8_t {
    Acrylic = 0,
    Mica    = 1,
    Solid   = 2,
};

struct BackdropState {
    bool is_win11_22h2        = false;
    bool backdrop_active      = false;
    bool provides_window_fill = false; // True when DWM SWCA Acrylic paints the tinted window background directly
    bool rounded_by_dwm       = false;
    bool high_contrast        = false;
};

[[nodiscard]] uint32_t QueryWindowsBuildNumber() noexcept;
[[nodiscard]] bool IsTransparencyEnabled() noexcept;

// Applies Win10/11 DWM dark mode, rounded corners, and opacity-aware Acrylic / Mica / Solid backdrop.
// Falls back cleanly to solid D2D rounded rendering on High Contrast, disabled transparency, or 100% opacity.
BackdropState ApplyWindowBackdrop(
    HWND               hwnd,
    BackdropPreference pref,
    bool               dark_mode,
    bool               high_contrast,
    int                opacity_percent = 50,
    bool               shadow_free_corners = false) noexcept;

} // namespace sr::ui
