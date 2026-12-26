#pragma once

namespace sr::platform {

// Installs the unhandled exception handler:
//   - Reserves stack guarantee via SetThreadStackGuarantee
//   - Registers SetUnhandledExceptionFilter
//   - NEVER loads dbghelp.dll until an actual unhandled exception occurs
//   - On crash: loads dbghelp.dll with LOAD_LIBRARY_SEARCH_SYSTEM32, writes minidump + ring log,
//     and caps crash directory to 3 newest files.
void InstallCrashHandler(const wchar_t* crash_dir, const wchar_t* version_str) noexcept;

// Restores the previous unhandled exception filter.
void UninstallCrashHandler() noexcept;

} // namespace sr::platform
