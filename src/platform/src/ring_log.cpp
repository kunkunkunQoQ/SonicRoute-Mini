#include "sr_platform/ring_log.hpp"

#include "sr_platform/win_raii.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace sr::platform {

namespace {

struct RingLogSlot {
    std::atomic<uint64_t> seq;        // 0 = empty, odd = write in progress, (ticket+1)*2 = published
    uint64_t              qpc_ticks;
    uint32_t              tid;
    uint8_t               level;
    char                  tag[15];
    char                  msg[156];
};

static_assert(sizeof(RingLogSlot) == kRingLogEntryBytes, "RingLogSlot must be exactly 192 bytes");
static_assert((kRingLogCapacity & (kRingLogCapacity - 1)) == 0, "kRingLogCapacity must be power of 2");

// Pure .bss static storage (~48 KB, zero heap alloc, zero binary size footprint)
RingLogSlot           g_slots[kRingLogCapacity];
std::atomic<uint64_t> g_write_ticket{0};

void CopySanitizedAscii(char* dst, size_t dst_cap, const char* src) noexcept {
    if (dst_cap == 0) return;
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < dst_cap && src[i] != '\0'; ++i) {
        const char c = src[i];
        dst[i] = (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
    }
    dst[i] = '\0';
}

const char* LevelToTag(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace: return "TRC";
    case LogLevel::Debug: return "DBG";
    case LogLevel::Info:  return "INF";
    case LogLevel::Warn:  return "WRN";
    case LogLevel::Error: return "ERR";
    case LogLevel::Fatal: return "FTL";
    }
    return "INF";
}

bool TryReadSlot(uint64_t ticket, RingLogEntry& out) noexcept {
    const RingLogSlot& slot = g_slots[ticket & (kRingLogCapacity - 1)];
    const uint64_t expected_pub = (ticket + 1ULL) << 1;

    const uint64_t s1 = slot.seq.load(std::memory_order_acquire);
    if (s1 != expected_pub) {
        return false;
    }

    out.seq       = ticket;
    out.qpc_ticks = slot.qpc_ticks;
    out.tid       = slot.tid;
    out.level     = static_cast<LogLevel>(slot.level);
    CopySanitizedAscii(out.tag, sizeof(out.tag), slot.tag);
    CopySanitizedAscii(out.msg, sizeof(out.msg), slot.msg);

    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t s2 = slot.seq.load(std::memory_order_relaxed);
    return s1 == s2;
}

// Stack-only directory creation (crash-safe, zero heap allocation)
void EnsureParentDirStack(const wchar_t* file_path) noexcept {
    if (file_path == nullptr) return;
    wchar_t buf[512]{};
    const size_t len = wcsnlen(file_path, std::size(buf) - 1);
    if (len == 0 || len >= std::size(buf) - 1) return;
    wmemcpy(buf, file_path, len);
    buf[len] = L'\0';

    size_t last_sep = len;
    for (size_t i = len; i > 0; --i) {
        if (buf[i - 1] == L'\\' || buf[i - 1] == L'/') {
            last_sep = i - 1;
            break;
        }
    }
    if (last_sep == len || last_sep <= 2) return;
    buf[last_sep] = L'\0';

    for (size_t i = 0; i < last_sep; ++i) {
        if (buf[i] == L'/') buf[i] = L'\\';
    }

    size_t start = 0;
    if (last_sep >= 3 && buf[1] == L':' && buf[2] == L'\\') {
        start = 3;
    }
    for (size_t i = start; i <= last_sep; ++i) {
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

bool EqualsWideCI(const wchar_t* a, const wchar_t* b) noexcept {
    return ::CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

uint64_t FileTimeToU64(FILETIME ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

// Stack-only top-K retention pruner (handles arbitrary file counts with O(K) stack space, zero heap alloc)
void PruneOldLogFilesStack(const wchar_t* full_path, uint32_t max_keep) noexcept {
    if (full_path == nullptr || max_keep == 0) return;
    if (max_keep > 16u) max_keep = 16u;

    const size_t full_len = wcsnlen(full_path, 511);
    if (full_len == 0 || full_len >= 511) return;

    size_t last_sep = full_len;
    for (size_t i = full_len; i > 0; --i) {
        if (full_path[i - 1] == L'\\' || full_path[i - 1] == L'/') {
            last_sep = i - 1;
            break;
        }
    }
    if (last_sep == full_len || last_sep + 1 >= full_len) return;

    const wchar_t* keep_filename = full_path + last_sep + 1;
    const wchar_t* dot = wcsrchr(keep_filename, L'.');
    const wchar_t* ext = (dot != nullptr && dot[1] != L'\0') ? dot : L".log";

    wchar_t dir[512]{};
    wmemcpy(dir, full_path, last_sep);
    dir[last_sep] = L'\0';

    wchar_t pattern[540]{};
    if (swprintf_s(pattern, L"%ls\\*%ls", dir, ext) < 0) {
        return;
    }

    struct KeptItem {
        uint64_t mtime = 0;
        wchar_t  name[MAX_PATH]{};
    };
    KeptItem top[16]{};
    uint32_t top_count = 0;

    auto is_newer = [](uint64_t m_a, const wchar_t* n_a, uint64_t m_b, const wchar_t* n_b) noexcept {
        if (m_a != m_b) return m_a > m_b;
        return ::CompareStringOrdinal(n_a, -1, n_b, -1, TRUE) == CSTR_GREATER_THAN;
    };

    // Pass 1: select the max_keep newest files (always pinning keep_filename)
    WIN32_FIND_DATAW fd{};
    HANDLE find = ::FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        const bool is_pinned = EqualsWideCI(fd.cFileName, keep_filename);
        const uint64_t mtime = is_pinned ? UINT64_MAX : FileTimeToU64(fd.ftLastWriteTime);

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

    // Pass 2: delete any matching file not in top[]
    find = ::FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        bool keep = false;
        for (uint32_t i = 0; i < top_count; ++i) {
            if (EqualsWideCI(fd.cFileName, top[i].name)) {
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

} // namespace

void Log(LogLevel level, const char* tag, const char* msg) noexcept {
    const uint64_t ticket = g_write_ticket.fetch_add(1ULL, std::memory_order_relaxed);
    RingLogSlot& slot = g_slots[ticket & (kRingLogCapacity - 1)];

    // Mark in-progress (odd sequence) before mutating payload
    slot.seq.store((ticket << 1) | 1ULL, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);

    LARGE_INTEGER qpc{};
    ::QueryPerformanceCounter(&qpc);
    slot.qpc_ticks = static_cast<uint64_t>(qpc.QuadPart);
    slot.tid       = ::GetCurrentThreadId();
    slot.level     = static_cast<uint8_t>(level);
    CopySanitizedAscii(slot.tag, sizeof(slot.tag), tag ? tag : "core");
    CopySanitizedAscii(slot.msg, sizeof(slot.msg), msg ? msg : "");

    // Publish even non-zero sequence with release semantics
    slot.seq.store((ticket + 1ULL) << 1, std::memory_order_release);
}

void LogFmt(LogLevel level, const char* tag, const char* fmt, ...) noexcept {
    char buf[156]{};
    if (fmt != nullptr) {
        va_list args;
        va_start(args, fmt);
        _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
        va_end(args);
    }
    Log(level, tag, buf);
}

size_t CopyRingLogEntries(RingLogEntry* out_entries, size_t max_entries) noexcept {
    if (out_entries == nullptr || max_entries == 0) {
        return 0;
    }

    const uint64_t end_ticket = g_write_ticket.load(std::memory_order_acquire);
    const uint64_t avail = end_ticket < kRingLogCapacity ? end_ticket : kRingLogCapacity;
    const uint64_t start_ticket = end_ticket - avail;

    const uint64_t effective_start = avail > max_entries ? (end_ticket - max_entries) : start_ticket;
    size_t written = 0;
    for (uint64_t t = effective_start; t < end_ticket && written < max_entries; ++t) {
        RingLogEntry entry{};
        if (TryReadSlot(t, entry)) {
            out_entries[written++] = entry;
        }
    }
    return written;
}

uint64_t RingLogTotalCount() noexcept {
    return g_write_ticket.load(std::memory_order_acquire);
}

void ClearRingLog() noexcept {
    g_write_ticket.store(0ULL, std::memory_order_release);
    for (size_t i = 0; i < kRingLogCapacity; ++i) {
        g_slots[i].seq.store(0ULL, std::memory_order_release);
    }
}

bool DumpToFile(const wchar_t* path, uint32_t max_retained_files) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    EnsureParentDirStack(path);

    UniqueFileHandle h(::CreateFileW(
        path,
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!h) {
        return false;
    }

    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    const double ticks_to_ms = freq.QuadPart > 0 ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    const uint64_t end_ticket = g_write_ticket.load(std::memory_order_acquire);
    const uint64_t start_ticket = end_ticket > kRingLogCapacity ? (end_ticket - kRingLogCapacity) : 0ULL;

    char header[128]{};
    const int hlen = _snprintf_s(
        header,
        sizeof(header),
        _TRUNCATE,
        "# SonicRoute Mini RingLog (total=%llu, window=%llu..%llu)\r\n",
        static_cast<unsigned long long>(end_ticket),
        static_cast<unsigned long long>(start_ticket),
        static_cast<unsigned long long>(end_ticket));
    if (hlen > 0) {
        DWORD written = 0;
        ::WriteFile(h.Get(), header, static_cast<DWORD>(hlen), &written, nullptr);
    }

    uint64_t base_qpc = 0;
    bool have_base = false;
    char line[256]{};

    for (uint64_t t = start_ticket; t < end_ticket; ++t) {
        RingLogEntry entry{};
        if (!TryReadSlot(t, entry)) {
            continue;
        }
        if (!have_base) {
            base_qpc = entry.qpc_ticks;
            have_base = true;
        }
        const double rel_ms = entry.qpc_ticks >= base_qpc
            ? static_cast<double>(entry.qpc_ticks - base_qpc) * ticks_to_ms
            : 0.0;

        const int len = _snprintf_s(
            line,
            sizeof(line),
            _TRUNCATE,
            "[%06llu][+%9.2fms][T:%05lu][%s][%s] %s\r\n",
            static_cast<unsigned long long>(entry.seq),
            rel_ms,
            static_cast<unsigned long>(entry.tid),
            LevelToTag(entry.level),
            entry.tag,
            entry.msg);
        if (len > 0) {
            DWORD written = 0;
            ::WriteFile(h.Get(), line, static_cast<DWORD>(len), &written, nullptr);
        }
    }

    ::FlushFileBuffers(h.Get());
    h.Reset();

    if (max_retained_files > 0) {
        PruneOldLogFilesStack(path, max_retained_files);
    }
    return true;
}

} // namespace sr::platform
