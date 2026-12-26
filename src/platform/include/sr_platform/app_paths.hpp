#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace sr::platform {

enum class DataDirMode : uint8_t {
    EnvOverride  = 0,
    Portable     = 1,
    LocalAppData = 2,
};

struct AppPaths {
    DataDirMode  mode = DataDirMode::LocalAppData;
    std::wstring exe_path;
    std::wstring exe_dir;
    std::wstring data_dir;
    std::wstring config_path;
    std::wstring logs_dir;
    std::wstring crashes_dir;
};

// Returns true iff path is a drive-absolute ("C:\...") or UNC/extended ("\\server\share...", "\\?\C:\...") path.
[[nodiscard]] bool IsAbsoluteWindowsPath(std::wstring_view path) noexcept;

// Resolves SonicRoute Mini runtime paths with strict precedence:
//   1. SONICROUTE_MINI_DATA_DIR environment variable (MUST be absolute; returns false if non-empty & relative)
//   2. Portable mode (<exe_dir>\portable.flag OR <exe_dir>\config.json with successful write-probe)
//   3. %LocalAppData%\SonicRouteMini
[[nodiscard]] bool ResolveAppPaths(AppPaths& out);

// Returns full path of the current executable.
[[nodiscard]] std::wstring GetCurrentExecutablePath();

} // namespace sr::platform
