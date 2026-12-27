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

// Static .bss crash-path scratch buffers (serialized by g_in_crash) so crash handling
// stays safe even on EXCEPTION_STACK_OVERFLOW with minimal stack usage.
struct CrashKept {
    uint64_t mtime = 0;
    wchar_t  name[MAX_PATH]{};
};

struct CrashScratch {
    wchar_t          dir_buf[512]{};
    wchar_t          base_name[128]{};
    wchar_t          log_path[780]{};
    wchar_t          dmp_name[160]{};
    wchar_t          dmp_path[780]{};
    wchar_t          pattern[560]{};
    wchar_t          del_path[780]{};
    WIN32_FIND_DATAW fd{};
    CrashKept        top[8]{};
    DWORD            crashing_tid = 0;
    DWORD            pid          = 0;
    EXCEPTION_POINTERS* ex_ptrs   = nullptr;
};

CrashScratch g_crash_scratch{};

void EnsureDirStatic(const wchar_t* dir_path) noexcept {
    if (dir_path == nullptr || dir_path[0] == L'\0') return;
    wchar_t* buf = g_crash_scratch.dir_buf;
    const size_t cap = std::size(g_crash_scratch.dir_buf);
    const size_t len = wcsnlen(dir_path, cap - 1u);
    if (len == 0 || len >= cap - 1u) return;
    wmemcpy(buf, dir_path, len);
    buf[len] = L'\0';

    for (size_t i = 0; i < len; ++i) {
        if (buf[i] == L'/') buf[i] = L'\\';
    }

    size_t start = 0;
    if (len >= 7 && buf[0] == L'\\' && buf[1] == L'\\' && buf[2] == L'?' && buf[3] == L'\\') {
        if (len >= 8 && (buf[4] == L'U' || buf[4] == L'u') && (buf[5] == L'N' || buf[5] == L'n')
            && (buf[6] == L'C' || buf[6] == L'c') && buf[7] == L'\\') {
            size_t srv = 8;
            while (srv < len && buf[srv] != L'\\') ++srv;
            size_t share = (srv < len) ? (srv + 1) : len;
            while (share < len && buf[share] != L'\\') ++share;
            start = (share < len) ? (share + 1) : len;
        } else if (buf[5] == L':' && buf[6] == L'\\') {
            start = 7;
        }
    } else if (len >= 3 && buf[1] == L':' && buf[2] == L'\\') {
        start = 3;
    } else if (len >= 2 && buf[0] == L'\\' && buf[1] == L'\\') {
        size_t srv = 2;
        while (srv < len && buf[srv] != L'\\') ++srv;
        size_t share = (srv < len) ? (srv + 1) : len;
        while (share < len && buf[share] != L'\\') ++share;
        start = (share < len) ? (share + 1) : len;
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

void PruneCrashPatternStatic(
    const wchar_t* dir,
    const wchar_t* ext,
    const wchar_t* pinned_name,
    uint32_t       max_keep) noexcept {
    if (dir == nullptr || dir[0] == L'\0' || max_keep == 0) return;
    if (max_keep > 8u) max_keep = 8u;

    const int pat_len = _snwprintf_s(
        g_crash_scratch.pattern, std::size(g_crash_scratch.pattern), _TRUNCATE, L"%ls\\*%ls", dir, ext);
    if (pat_len <= 0 || static_cast<size_t>(pat_len) >= std::size(g_crash_scratch.pattern) - 1u) return;

    auto& top = g_crash_scratch.top;
    uint32_t top_count = 0;

    auto is_newer = [](uint64_t ma, const wchar_t* na, uint64_t mb, const wchar_t* nb) noexcept {
        if (ma != mb) return ma > mb;
        return ::CompareStringOrdinal(na, -1, nb, -1, TRUE) == CSTR_GREATER_THAN;
    };

    auto& fd = g_crash_scratch.fd;
    HANDLE find = ::FindFirstFileW(g_crash_scratch.pattern, &fd);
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

    find = ::FindFirstFileW(g_crash_scratch.pattern, &fd);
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
            const int dlen = _snwprintf_s(
                g_crash_scratch.del_path, std::size(g_crash_scratch.del_path), _TRUNCATE, L"%ls\\%ls", dir, fd.cFileName);
            if (dlen > 0 && static_cast<size_t>(dlen) < std::size(g_crash_scratch.del_path) - 1u) {
                ::DeleteFileW(g_crash_scratch.del_path);
            }
        }
    } while (::FindNextFileW(find, &fd) != FALSE);
    ::FindClose(find);
}

void WriteCrashArtifactsImpl() noexcept {
    if (g_crash_dir[0] == L'\0') {
        return;
    }

    EnsureDirStatic(g_crash_dir);

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const wchar_t* ver = g_version_str[0] != L'\0' ? g_version_str : L"0.0.0";

    const int blen = _snwprintf_s(
        g_crash_scratch.base_name,
        std::size(g_crash_scratch.base_name),
        _TRUNCATE,
        L"SonicRouteMini-%ls-%04u%02u%02u-%02u%02u%02u-%lu",
        ver,
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned long>(g_crash_scratch.pid));
    if (blen <= 0) {
        return;
    }

    // 1. Dump ring log (retaining max 3 crash logs)
    const int llen = _snwprintf_s(
        g_crash_scratch.log_path,
        std::size(g_crash_scratch.log_path),
        _TRUNCATE,
        L"%ls\\%ls.log",
        g_crash_dir,
        g_crash_scratch.base_name);
    if (llen > 0 && static_cast<size_t>(llen) < std::size(g_crash_scratch.log_path) - 1u) {
        (void)DumpToFile(g_crash_scratch.log_path, kMaxCrashFilesRetained);
    }

    // 2. Dynamically load dbghelp.dll ONLY now during crash
    HMODULE dbghelp = ::LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dbghelp != nullptr) {
        const auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
            ::GetProcAddress(dbghelp, "MiniDumpWriteDump"));
        if (write_dump != nullptr) {
            const int nlen = _snwprintf_s(
                g_crash_scratch.dmp_name,
                std::size(g_crash_scratch.dmp_name),
                _TRUNCATE,
                L"%ls.dmp",
                g_crash_scratch.base_name);
            const int plen = _snwprintf_s(
                g_crash_scratch.dmp_path,
                std::size(g_crash_scratch.dmp_path),
                _TRUNCATE,
                L"%ls\\%ls",
                g_crash_dir,
                g_crash_scratch.dmp_name);
            if (nlen > 0 && plen > 0 &&
                static_cast<size_t>(plen) < std::size(g_crash_scratch.dmp_path) - 1u) {
                HANDLE hFile = ::CreateFileW(
                    g_crash_scratch.dmp_path,
                    GENERIC_WRITE,
                    0,
                    nullptr,
                    CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr);
                if (hFile != INVALID_HANDLE_VALUE) {
                    MINIDUMP_EXCEPTION_INFORMATION mei{};
                    mei.ThreadId          = g_crash_scratch.crashing_tid;
                    mei.ExceptionPointers = g_crash_scratch.ex_ptrs;
                    mei.ClientPointers    = FALSE;

                    const auto dump_type = static_cast<MINIDUMP_TYPE>(
                        MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);

                    (void)write_dump(
                        ::GetCurrentProcess(),
                        g_crash_scratch.pid,
                        hFile,
                        dump_type,
                        g_crash_scratch.ex_ptrs != nullptr ? &mei : nullptr,
                        nullptr,
                        nullptr);
                    ::CloseHandle(hFile);

                    PruneCrashPatternStatic(g_crash_dir, L".dmp", g_crash_scratch.dmp_name, kMaxCrashFilesRetained);
                }
            }
        }
        ::FreeLibrary(dbghelp);
    }
}

DWORD WINAPI CrashDumpHelperThreadProc(LPVOID /*param*/) noexcept {
    WriteCrashArtifactsImpl();
    return 0;
}

LONG WINAPI UnhandledExceptionCallback(EXCEPTION_POINTERS* ex_ptrs) noexcept {
    if (g_in_crash.exchange(1, std::memory_order_acq_rel) != 0) {
        // A peer thread is already writing crash artifacts; block instead of terminating mid-dump.
        ::Sleep(INFINITE);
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

    g_crash_scratch.crashing_tid = ::GetCurrentThreadId();
    g_crash_scratch.pid          = ::GetCurrentProcessId();
    g_crash_scratch.ex_ptrs      = ex_ptrs;

    // Run log dump + MiniDumpWriteDump on a fresh helper thread so stack-overflow crashes on
    // any thread survive and produce an accurate crashing-thread stack trace.
    HANDLE helper = ::CreateThread(nullptr, 0, &CrashDumpHelperThreadProc, nullptr, 0, nullptr);
    if (helper != nullptr) {
        (void)::WaitForSingleObject(helper, 5000u);
        ::CloseHandle(helper);
    } else {
        WriteCrashArtifactsImpl();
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
        wcsncpy_s(g_version_str, L"1.01", _TRUNCATE);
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
