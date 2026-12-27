#include "sr_platform/atomic_file.hpp"

#include <cstdio>

namespace sr::platform {

namespace {

bool IsRetryableReplaceError(DWORD err) noexcept {
    return err == ERROR_SHARING_VIOLATION           // 32
        || err == ERROR_LOCK_VIOLATION              // 33
        || err == ERROR_UNABLE_TO_REMOVE_REPLACED   // 1175
        || err == ERROR_UNABLE_TO_MOVE_REPLACEMENT  // 1176
        || err == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2; // 1177
}

DWORD QueryFileAttrsNoThrow(std::wstring_view path) noexcept {
    if (path.empty()) return INVALID_FILE_ATTRIBUTES;
    if (path.size() < MAX_PATH) {
        wchar_t buf[MAX_PATH]{};
        wmemcpy(buf, path.data(), path.size());
        buf[path.size()] = L'\0';
        return ::GetFileAttributesW(buf);
    }
    try {
        std::wstring owned(path);
        return ::GetFileAttributesW(owned.c_str());
    } catch (...) {
        return INVALID_FILE_ATTRIBUTES;
    }
}

std::wstring ParentDirectoryOf(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) {
        return {};
    }
    if (slash == 2 && path[1] == L':') {
        return std::wstring(path.substr(0, 3)); // Keep drive root "C:\"
    }
    if (slash == 6 && path.size() >= 7 && path[0] == L'\\' && path[1] == L'\\'
        && path[2] == L'?' && path[3] == L'\\' && path[5] == L':') {
        return std::wstring(path.substr(0, 7)); // Keep extended drive root "\\?\C:\"
    }
    return std::wstring(path.substr(0, slash));
}

bool WriteAllBytes(HANDLE file, std::string_view data, DWORD& out_err) noexcept {
    size_t offset = 0;
    while (offset < data.size()) {
        const size_t remaining = data.size() - offset;
        const DWORD chunk = remaining > 0x10000000u ? 0x10000000u : static_cast<DWORD>(remaining);
        DWORD written = 0;
        if (::WriteFile(file, data.data() + offset, chunk, &written, nullptr) == FALSE) {
            out_err = ::GetLastError();
            return false;
        }
        if (written == 0) {
            out_err = ERROR_WRITE_FAULT;
            return false;
        }
        offset += static_cast<size_t>(written);
    }
    return true;
}

std::wstring MakeUniqueSibling(std::wstring_view target, DWORD pid, int64_t qpc, const wchar_t* suffix) {
    wchar_t tag[64]{};
    swprintf_s(tag, L".%lu.%lld.%ls", static_cast<unsigned long>(pid), static_cast<long long>(qpc), suffix);
    std::wstring out;
    out.reserve(target.size() + 64);
    out.append(target);
    out.append(tag);
    return out;
}

} // namespace

bool FileExists(std::wstring_view path) noexcept {
    const DWORD attrs = QueryFileAttrsNoThrow(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirectoryExists(std::wstring_view path) noexcept {
    const DWORD attrs = QueryFileAttrsNoThrow(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool EnsureDirectoryExists(std::wstring_view dir_path, DWORD* out_win32_error) {
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    if (dir_path.empty()) {
        if (out_win32_error) *out_win32_error = ERROR_INVALID_PARAMETER;
        return false;
    }

    std::wstring norm(dir_path);
    for (wchar_t& ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    const size_t min_root_len = (norm.size() >= 7 && norm[0] == L'\\' && norm[1] == L'\\'
                              && norm[2] == L'?' && norm[3] == L'\\' && norm[5] == L':' && norm[6] == L'\\')
        ? 7u
        : 3u;
    while (norm.size() > min_root_len && norm.back() == L'\\') {
        norm.pop_back();
    }

    if (DirectoryExists(norm)) {
        return true;
    }

    // Determine starting scan offset past drive prefix ("C:\"), extended drive ("\\?\C:\"),
    // extended UNC ("\\?\UNC\server\share\"), or UNC ("\\server\share\")
    size_t start_pos = 0;
    if (norm.size() >= 3 && norm[1] == L':' && norm[2] == L'\\') {
        start_pos = 3;
    } else if (norm.size() >= 2 && norm[0] == L'\\' && norm[1] == L'\\') {
        if (norm.size() >= 8 && norm[2] == L'?' && norm[3] == L'\\'
            && (norm[4] == L'U' || norm[4] == L'u')
            && (norm[5] == L'N' || norm[5] == L'n')
            && (norm[6] == L'C' || norm[6] == L'c')
            && norm[7] == L'\\') {
            const size_t srv_end = norm.find(L'\\', 8);
            if (srv_end == std::wstring::npos) {
                if (out_win32_error) *out_win32_error = ERROR_BAD_PATHNAME;
                return false;
            }
            const size_t share_end = norm.find(L'\\', srv_end + 1);
            if (share_end == std::wstring::npos) {
                return DirectoryExists(norm);
            }
            start_pos = share_end + 1;
        } else if (norm.size() >= 7 && norm[2] == L'?' && norm[3] == L'\\' && norm[5] == L':' && norm[6] == L'\\') {
            start_pos = 7;
        } else {
            const size_t srv_end = norm.find(L'\\', 2);
            if (srv_end == std::wstring::npos) {
                if (out_win32_error) *out_win32_error = ERROR_BAD_PATHNAME;
                return false;
            }
            const size_t share_end = norm.find(L'\\', srv_end + 1);
            if (share_end == std::wstring::npos) {
                return DirectoryExists(norm);
            }
            start_pos = share_end + 1;
        }
    }

    size_t pos = start_pos;
    while (pos <= norm.size()) {
        const size_t next = norm.find(L'\\', pos);
        const std::wstring prefix = (next == std::wstring::npos) ? norm : norm.substr(0, next);
        if (!prefix.empty() && !DirectoryExists(prefix)) {
            if (::CreateDirectoryW(prefix.c_str(), nullptr) == FALSE) {
                const DWORD err = ::GetLastError();
                if (err != ERROR_ALREADY_EXISTS || !DirectoryExists(prefix)) {
                    if (out_win32_error) *out_win32_error = err;
                    return false;
                }
            }
        }
        if (next == std::wstring::npos) {
            break;
        }
        pos = next + 1;
    }

    return DirectoryExists(norm);
}

AtomicFileResult WriteFileAtomicUtf8(
    std::wstring_view         target_path,
    std::string_view          utf8_content,
    const AtomicWriteOptions& options) {
    AtomicFileResult result{};
    if (target_path.empty()) {
        result.win32_error = ERROR_INVALID_PARAMETER;
        return result;
    }

    const std::wstring target(target_path);
    const std::wstring parent = ParentDirectoryOf(target);
    if (!parent.empty()) {
        DWORD dir_err = ERROR_SUCCESS;
        if (!EnsureDirectoryExists(parent, &dir_err)) {
            result.win32_error = dir_err;
            return result;
        }
    }

    LARGE_INTEGER qpc{};
    ::QueryPerformanceCounter(&qpc);
    const DWORD pid = ::GetCurrentProcessId();

    const std::wstring tmp_path      = MakeUniqueSibling(target, pid, qpc.QuadPart, L"tmp");
    const std::wstring rollback_path = MakeUniqueSibling(target, pid, qpc.QuadPart, L"rollback");
    const std::wstring bak_path      = target + L".bak";

    // Step 1: Create, write, flush, and close unique temp file
    {
        UniqueFileHandle h(::CreateFileW(
            tmp_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (!h) {
            result.win32_error = ::GetLastError();
            return result;
        }

        DWORD write_err = ERROR_SUCCESS;
        if (!WriteAllBytes(h.Get(), utf8_content, write_err)) {
            h.Reset();
            ::DeleteFileW(tmp_path.c_str());
            result.win32_error = write_err;
            return result;
        }

        if (options.flush_file_buffers) {
            if (::FlushFileBuffers(h.Get()) == FALSE) {
                result.win32_error = ::GetLastError();
                h.Reset();
                ::DeleteFileW(tmp_path.c_str());
                return result;
            }
        }
    }

    // Step 2: Atomic publish with at most 2 retries (5 ms / 15 ms) ONLY on errors 32 / 33 / 1175
    static constexpr DWORD kRetryDelaysMs[2] = {5u, 15u};
    DWORD last_err = ERROR_SUCCESS;

    for (int attempt = 0; attempt < 3; ++attempt) {
        const bool target_exists = FileExists(target);
        if (!target_exists) {
            if (::MoveFileExW(tmp_path.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE) {
                result.ok = true;
                result.win32_error = ERROR_SUCCESS;
                return result;
            }
            last_err = ::GetLastError();
            // If target appeared concurrently, immediately try ReplaceFileW on the same pass
            if (last_err != ERROR_ALREADY_EXISTS && last_err != ERROR_FILE_EXISTS) {
                if (attempt < 2 && IsRetryableReplaceError(last_err) && FileExists(tmp_path)) {
                    ::Sleep(kRetryDelaysMs[attempt]);
                    continue;
                }
                break;
            }
        }

        // Target exists: atomic swap via ReplaceFileW keeping previous target in rollback_path
        ::DeleteFileW(rollback_path.c_str());
        const BOOL replaced = ::ReplaceFileW(
            target.c_str(),
            tmp_path.c_str(),
            rollback_path.c_str(),
            REPLACEFILE_IGNORE_MERGE_ERRORS,
            nullptr,
            nullptr);

        if (replaced != FALSE) {
            if (options.create_backup) {
                if (::MoveFileExW(
                        rollback_path.c_str(),
                        bak_path.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
                    // Best-effort fallback copy + cleanup so no stray .rollback file remains
                    ::CopyFileW(rollback_path.c_str(), bak_path.c_str(), FALSE);
                    ::DeleteFileW(rollback_path.c_str());
                }
            } else {
                ::DeleteFileW(rollback_path.c_str());
            }
            result.ok = true;
            result.win32_error = ERROR_SUCCESS;
            return result;
        }

        last_err = ::GetLastError();

        // Rollback recovery if target disappeared mid-ReplaceFileW
        if (!FileExists(target) && FileExists(rollback_path)) {
            if (::MoveFileExW(rollback_path.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE) {
                result.recovered_from_rollback = true;
            }
        }

        if (attempt < 2 && IsRetryableReplaceError(last_err) && FileExists(tmp_path)) {
            ::Sleep(kRetryDelaysMs[attempt]);
            continue;
        }
        break;
    }

    // Cleanup leftovers on failure (never delete rollback if target is missing)
    ::DeleteFileW(tmp_path.c_str());
    if (FileExists(target)) {
        ::DeleteFileW(rollback_path.c_str());
    }
    result.ok = false;
    result.win32_error = last_err;
    return result;
}

bool ReadFileUtf8(
    std::wstring_view path,
    std::string&      out_utf8,
    size_t            max_bytes,
    DWORD*            out_win32_error) {
    out_utf8.clear();
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    if (path.empty()) {
        if (out_win32_error) *out_win32_error = ERROR_INVALID_PARAMETER;
        return false;
    }

    const std::wstring owned(path);
    UniqueFileHandle h(::CreateFileW(
        owned.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr));
    if (!h) {
        if (out_win32_error) *out_win32_error = ::GetLastError();
        return false;
    }

    LARGE_INTEGER size_li{};
    if (::GetFileSizeEx(h.Get(), &size_li) == FALSE || size_li.QuadPart < 0) {
        if (out_win32_error) *out_win32_error = ::GetLastError();
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(size_li.QuadPart);
    if (file_size > static_cast<uint64_t>(max_bytes)) {
        if (out_win32_error) *out_win32_error = ERROR_FILE_TOO_LARGE;
        return false;
    }

    out_utf8.resize(static_cast<size_t>(file_size));
    size_t offset = 0;
    while (offset < out_utf8.size()) {
        const size_t remaining = out_utf8.size() - offset;
        const DWORD chunk = remaining > 0x10000000u ? 0x10000000u : static_cast<DWORD>(remaining);
        DWORD bytes_read = 0;
        if (::ReadFile(h.Get(), out_utf8.data() + offset, chunk, &bytes_read, nullptr) == FALSE) {
            if (out_win32_error) *out_win32_error = ::GetLastError();
            out_utf8.clear();
            return false;
        }
        if (bytes_read == 0) {
            break;
        }
        offset += static_cast<size_t>(bytes_read);
    }
    out_utf8.resize(offset);
    return true;
}

bool QuarantineCorruptFile(
    std::wstring_view target_path,
    std::wstring*     out_quarantine_path,
    DWORD*            out_win32_error) {
    if (out_quarantine_path) out_quarantine_path->clear();
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    if (target_path.empty()) {
        if (out_win32_error) *out_win32_error = ERROR_INVALID_PARAMETER;
        return false;
    }

    const std::wstring target(target_path);
    if (!FileExists(target)) {
        if (out_win32_error) *out_win32_error = ERROR_FILE_NOT_FOUND;
        return false;
    }

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t stamp[48]{};
    swprintf_s(
        stamp,
        L".corrupt-%04u%02u%02u-%02u%02u%02u",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond));

    const std::wstring base = target + stamp;
    DWORD last_err = ERROR_ALREADY_EXISTS;

    for (int seq = 0; seq < 100; ++seq) {
        std::wstring candidate = base;
        if (seq > 0) {
            wchar_t seq_buf[16]{};
            swprintf_s(seq_buf, L"-%d", seq);
            candidate.append(seq_buf);
        }
        if (::MoveFileExW(target.c_str(), candidate.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE) {
            if (out_quarantine_path) *out_quarantine_path = std::move(candidate);
            return true;
        }
        last_err = ::GetLastError();
        if (last_err != ERROR_ALREADY_EXISTS && last_err != ERROR_FILE_EXISTS) {
            break;
        }
    }

    if (out_win32_error) *out_win32_error = last_err;
    return false;
}

} // namespace sr::platform
