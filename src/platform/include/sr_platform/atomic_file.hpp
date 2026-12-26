#pragma once

#include "sr_platform/win_raii.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace sr::platform {

struct AtomicWriteOptions {
    bool create_backup      = true;  // Promote previous target to <target>.bak
    bool flush_file_buffers = true;  // FlushFileBuffers on temp file prior to atomic swap
};

struct AtomicFileResult {
    bool  ok                      = false;
    DWORD win32_error             = ERROR_SUCCESS;
    bool  recovered_from_rollback = false;
};

// Writes UTF-8 content atomically:
//   <target>.<pid>.<qpc>.tmp -> ReplaceFileW (with rollback + optional .bak) or MoveFileExW
//   -> 2 retries (5 ms / 15 ms) ONLY on Win32 errors 32 / 33 / 1175
//   -> automatic rollback recovery if target disappeared mid-replace.
[[nodiscard]] AtomicFileResult WriteFileAtomicUtf8(
    std::wstring_view         target_path,
    std::string_view          utf8_content,
    const AtomicWriteOptions& options = {});

// Reads a UTF-8 file up to max_bytes (default 1 MiB) without modifying bytes.
[[nodiscard]] bool ReadFileUtf8(
    std::wstring_view path,
    std::string&      out_utf8,
    size_t            max_bytes = 1024u * 1024u,
    DWORD*            out_win32_error = nullptr);

// Renames <target> to <target>.corrupt-YYYYMMDD-HHMMSS (with collision suffix if needed).
[[nodiscard]] bool QuarantineCorruptFile(
    std::wstring_view target_path,
    std::wstring*     out_quarantine_path = nullptr,
    DWORD*            out_win32_error = nullptr);

// Recursively creates missing directories along dir_path.
[[nodiscard]] bool EnsureDirectoryExists(
    std::wstring_view dir_path,
    DWORD*            out_win32_error = nullptr);

[[nodiscard]] bool FileExists(std::wstring_view path) noexcept;
[[nodiscard]] bool DirectoryExists(std::wstring_view path) noexcept;

} // namespace sr::platform
