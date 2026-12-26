#pragma once

#include "sr_platform/win_raii.hpp"

#include <string>
#include <string_view>

namespace sr::platform {

// Builds "\"<exe_path>\" --minimized"
[[nodiscard]] std::wstring BuildAutostartCommandLine(std::wstring_view exe_path);

// Checks HKCU\Software\Microsoft\Windows\CurrentVersion\Run value "SonicRouteMini"
// and verifies it points to the current executable path.
[[nodiscard]] bool IsAutostartEnabled() noexcept;

// Sets or deletes HKCU\Software\Microsoft\Windows\CurrentVersion\Run value "SonicRouteMini".
[[nodiscard]] bool SetAutostartEnabled(bool enable, DWORD* out_win32_error = nullptr) noexcept;

} // namespace sr::platform
