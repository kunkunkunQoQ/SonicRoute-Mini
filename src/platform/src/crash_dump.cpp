#include "sr_platform/crash_dump.hpp"

#include "sr_platform/ring_log.hpp"
#include "sr_platform/win_raii.hpp"

#include <minidumpapiset.h>

#include <atomic>
#include <cstdio>
#include <cwchar>

namespace sr::platform {

namespace {

inline constexpr uint32_t kMaxCrashFilesRetained = 3u;

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(
    HANDLE                            hProcess,
    DWORD                             ProcessId,
    HANDLE                            hFile,
    MINIDUMP_TYPE                     DumpType,
    PMINIDUMP_EXCEPTION_INFORMATION   ExceptionParam,
    PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
    PMINIDUMP_CALLBACK_INFORMATION    CallbackParam);

wchar_t                      g_crash_dir[512]{};
wchar_t                      g_version_str[64]{};
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;
std::atomic<LONG>            g_in_crash{0};
std::atomic<bool>            g_installed{false};

void EnsureDirStack(const wchar_t* dir_path) noexcept {
    if (dir_path == nullptr || dir_path[0] == L'\0') return;
    wchar_t buf[512]{};
    const size_t len = wcsnlen(dir_path, std::size(buf) - 1);
    if (len == 0 || len >= std::size(buf) - 1) return;
    wmemcpy(buf, dir_path, len);
    buf[len] = L'\0';

    for (size_t i = 0; i < len; ++i) {
        if (buf[i] == L'/') buf[i] = L'\\';
    }

    size_t start = 0;
    if (len >= 3 && buf[1] == L':' && buf[2] == L'\\') {
        start = 3;
    }
    for (size_t i = start; i <= len; ++i) {
        if (buf[i] == L'\\' || buf[i] == L'\0') {
            const wchar_t saved = buf[i];
            buf[i] = L'\0';
            if (buf[0] != L'\0') {
                ::CreateDirectoryW(buf, nullptr);
            }
            buf[i] = saved;
        }
    }
}

uint64_t FtToU64(FILETIME ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

bool EqWideCI(const wchar_t* a, const wchar_t* b) noexcept {
    return ::CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

void PruneCrashPatternStack(
    const wchar_t* dir,
    const wchar_t* ext,
    const wchar_t* pinned_name,
    uint32_t       max_keep) noexcept {
    if (dir == nullptr || dir[0] == L'\0' || max_keep == 0) return;
    if (max_keep > 8u) max_keep = 8u;

    wchar_t pattern[560]{};
    if (swprintf_s(pattern, L"%ls\\*%ls", dir, ext) < 0) return;

    struct Kept {
        uint64_t mtime = 0;
        wchar_t  name[MAX_PATH]{};
    };
    Kept top[8]{};
    uint32_t top_count = 0;

    auto is_newer = [](uint64_t ma, const wchar_t* na, uint64_t mb, const wchar_t* nb) noexcept {
        if (ma != mb) return ma > mb;
        return ::CompareStringOrdinal(na, -1, nb, -1, TRUE) == CSTR_GREATER_THAN;
    };

    WIN32_FIND_DATAW fd{};
    HANDLE find = ::FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) return;

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const bool pinned = pinned_name != nullptr && EqWideCI(fd.cFileName, pinned_name);
        const uint64_t mtime = pinned ? UINT64_MAX : FtToU64(fd.ftLastWriteTime);

        if (top_count < max_keep) {
            top[top_count].mtime = mtime;
            wcsncpy_s(top[top_count].name, fd.cFileName, _TRUNCATE);
            ++top_count;
        } else {
            uint32_t worst = 0;
            for (uint32_t i = 1; i < top_count; ++i) {
                if (is_newer(top[worst].mtime, top[worst].name, top[i].mtime, top[i].name)) {
                    worst = i;
                }
            }
            if (is_newer(mtime, fd.cFileName, top[worst].mtime, top[worst].name)) {
                top[worst].mtime = mtime;
                wcsncpy_s(top[worst].name, fd.cFileName, _TRUNCATE);
            }
        }
    } while (::FindNextFileW(find, &fd) != FALSE);
    ::FindClose(find);

    find = ::FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) return;

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        bool keep = false;
        for (uint32_t i = 0; i < top_count; ++i) {
            if (EqWideCI(fd.cFileName, top[i].name)) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            wchar_t del_path[640]{};
            if (swprintf_s(del_path, L"%ls\\%ls", dir, fd.cFileName) > 0) {
                ::DeleteFileW(del_path);
            }
        }
    } while (::FindNextFileW(find, &fd) != FALSE);
    ::FindClose(find);
}

LONG WINAPI UnhandledExceptionCallback(EXCEPTION_POINTERS* ex_ptrs) noexcept {
    if (g_in_crash.exchange(1, std::memory_order_acq_rel) != 0) {
        return EXCEPTION_EXECUTE_HANDLER;
    }

    const DWORD code = (ex_ptrs != nullptr && ex_ptrs->ExceptionRecord != nullptr)
        ? ex_ptrs->ExceptionRecord->ExceptionCode
        : 0u;
    const void* addr = (ex_ptrs != nullptr && ex_ptrs->ExceptionRecord != nullptr)
        ? ex_ptrs->ExceptionRecord->ExceptionAddress
        : nullptr;
    LogFmt(LogLevel::Fatal, "crash", "Unhandled exception code=0x%08lX addr=%p",
           static_cast<unsigned long>(code), addr);

    if (g_crash_dir[0] != L'\0') {
        EnsureDirStack(g_crash_dir);

        SYSTEMTIME st{};
        ::GetLocalTime(&st);
        const DWORD pid = ::GetCurrentProcessId();
        const wchar_t* ver = g_version_str[0] != L'\0' ? g_version_str : L"0.0.0";

        wchar_t base_name[128]{};
        swprintf_s(
            base_name,
            L"SonicRouteMini-%ls-%04u%02u%02u-%02u%02u%02u-%lu",
            ver,
            static_cast<unsigned>(st.wYear),
            static_cast<unsigned>(st.wMonth),
            static_cast<unsigned>(st.wDay),
            static_cast<unsigned>(st.wHour),
            static_cast<unsigned>(st.wMinute),
            static_cast<unsigned>(st.wSecond),
            static_cast<unsigned long>(pid));

        // 1. Dump ring log (retaining max 3 crash logs)
        wchar_t log_path[640]{};
        if (swprintf_s(log_path, L"%ls\\%ls.log", g_crash_dir, base_name) > 0) {
            (void)DumpToFile(log_path, kMaxCrashFilesRetained);
        }

        // 2. Dynamically load dbghelp.dll ONLY now during crash
        HMODULE dbghelp = ::LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dbghelp != nullptr) {
            const auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
                ::GetProcAddress(dbghelp, "MiniDumpWriteDump"));
            if (write_dump != nullptr) {
                wchar_t dmp_name[160]{};
                wchar_t dmp_path[640]{};
                if (swprintf_s(dmp_name, L"%ls.dmp", base_name) > 0 &&
                    swprintf_s(dmp_path, L"%ls\\%ls", g_crash_dir, dmp_name) > 0) {
                    HANDLE hFile = ::CreateFileW(
                        dmp_path,
                        GENERIC_WRITE,
                        0,
                        nullptr,
                        CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL,
                        nullptr);
                    if (hFile != INVALID_HANDLE_VALUE) {
                        MINIDUMP_EXCEPTION_INFORMATION mei{};
                        mei.ThreadId          = ::GetCurrentThreadId();
                        mei.ExceptionPointers = ex_ptrs;
                        mei.ClientPointers    = FALSE;

                        const auto dump_type = static_cast<MINIDUMP_TYPE>(
                            MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);

                        (void)write_dump(
                            ::GetCurrentProcess(),
                            pid,
                            hFile,
                            dump_type,
                            ex_ptrs != nullptr ? &mei : nullptr,
                            nullptr,
                            nullptr);
                        ::CloseHandle(hFile);

                        PruneCrashPatternStack(g_crash_dir, L".dmp", dmp_name, kMaxCrashFilesRetained);
                    }
                }
            }
            ::FreeLibrary(dbghelp);
        }
    }

    return EXCEPTION_EXECUTE_HANDLER;
}

} // namespace

void InstallCrashHandler(const wchar_t* crash_dir, const wchar_t* version_str) noexcept {
    if (crash_dir != nullptr) {
        wcsncpy_s(g_crash_dir, crash_dir, _TRUNCATE);
        size_t len = wcsnlen(g_crash_dir, std::size(g_crash_dir));
        while (len > 3 && (g_crash_dir[len - 1] == L'\\' || g_crash_dir[len - 1] == L'/')) {
            g_crash_dir[--len] = L'\0';
        }
    } else {
        g_crash_dir[0] = L'\0';
    }

    if (version_str != nullptr) {
        wcsncpy_s(g_version_str, version_str, _TRUNCATE);
    } else {
        wcsncpy_s(g_version_str, L"1.0.0", _TRUNCATE);
    }

    ULONG stack_guarantee = 32768u;
    (void)::SetThreadStackGuarantee(&stack_guarantee);

    if (!g_installed.exchange(true, std::memory_order_acq_rel)) {
        g_prev_filter = ::SetUnhandledExceptionFilter(&UnhandledExceptionCallback);
    } else {
        (void)::SetUnhandledExceptionFilter(&UnhandledExceptionCallback);
    }
}

void UninstallCrashHandler() noexcept {
    if (g_installed.exchange(false, std::memory_order_acq_rel)) {
        (void)::SetUnhandledExceptionFilter(g_prev_filter);
        g_prev_filter = nullptr;
    }
}

} // namespace sr::platform
