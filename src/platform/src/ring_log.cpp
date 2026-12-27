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

void CopySanitizedAsciiBounded(char* dst, size_t dst_cap, const char* src, size_t src_max) noexcept {
    if (dst_cap == 0) return;
    if (src == nullptr || src_max == 0) {
        dst[0] = '\0';
        return;
    }
    const size_t limit = (dst_cap - 1u < src_max) ? (dst_cap - 1u) : src_max;
    size_t i = 0;
    for (; i < limit && src[i] != '\0'; ++i) {
        const char c = src[i];
        dst[i] = (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
    }
    dst[i] = '\0';
}

void CopySanitizedAscii(char* dst, size_t dst_cap, const char* src) noexcept {
    if (dst_cap == 0) return;
    CopySanitizedAsciiBounded(dst, dst_cap, src, dst_cap - 1u);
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
    CopySanitizedAsciiBounded(out.tag, sizeof(out.tag), slot.tag, sizeof(slot.tag));
    CopySanitizedAsciiBounded(out.msg, sizeof(out.msg), slot.msg, sizeof(slot.msg));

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
    if (last_sep >= 7 && buf[0] == L'\\' && buf[1] == L'\\' && buf[2] == L'?' && buf[3] == L'\\') {
        if (last_sep >= 8 && (buf[4] == L'U' || buf[4] == L'u') && (buf[5] == L'N' || buf[5] == L'n')
            && (buf[6] == L'C' || buf[6] == L'c') && buf[7] == L'\\') {
            size_t srv = 8;
            while (srv < last_sep && buf[srv] != L'\\') ++srv;
            size_t share = (srv < last_sep) ? (srv + 1) : last_sep;
            while (share < last_sep && buf[share] != L'\\') ++share;
            start = (share < last_sep) ? (share + 1) : last_sep;
        } else if (buf[5] == L':' && buf[6] == L'\\') {
            start = 7;
        }
    } else if (last_sep >= 3 && buf[1] == L':' && buf[2] == L'\\') {
        start = 3;
    } else if (last_sep >= 2 && buf[0] == L'\\' && buf[1] == L'\\') {
        size_t srv = 2;
        while (srv < last_sep && buf[srv] != L'\\') ++srv;
        size_t share = (srv < last_sep) ? (srv + 1) : last_sep;
        while (share < last_sep && buf[share] != L'\\') ++share;
        start = (share < last_sep) ? (share + 1) : last_sep;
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
    const int pat_len = _snwprintf_s(pattern, std::size(pattern), _TRUNCATE, L"%ls\\*%ls", dir, ext);
    if (pat_len <= 0 || static_cast<size_t>(pat_len) >= std::size(pattern) - 1u) {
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
            wchar_t del_path[780]{};
            const int dlen = _snwprintf_s(del_path, std::size(del_path), _TRUNCATE, L"%ls\\%ls", dir, fd.cFileName);
            if (dlen > 0 && static_cast<size_t>(dlen) < std::size(del_path) - 1u) {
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

    // Mark in-progress (odd sequence) before mutating payload; acq_rel fence prevents payload
    // stores from reordering before the odd sequence store on weakly-ordered architectures (ARM64).
    slot.seq.store((ticket << 1) | 1ULL, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acq_rel);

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
    const uint64_t qpc_freq = freq.QuadPart > 0 ? static_cast<uint64_t>(freq.QuadPart) : 0ULL;

    const uint64_t end_ticket = g_write_ticket.load(std::memory_order_acquire);
    const uint64_t start_ticket = end_ticket > kRingLogCapacity ? (end_ticket - kRingLogCapacity) : 0ULL;

    auto write_all = [&](const char* data, size_t len) noexcept -> bool {
        size_t off = 0;
        while (off < len) {
            DWORD written = 0;
            if (::WriteFile(h.Get(), data + off, static_cast<DWORD>(len - off), &written, nullptr) == FALSE ||
                written == 0) {
                return false;
            }
            off += static_cast<size_t>(written);
        }
        return true;
    };

    bool write_ok = true;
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
        write_ok = write_all(header, static_cast<size_t>(hlen));
    }

    uint64_t base_qpc = 0;
    bool have_base = false;
    char line[256]{};

    for (uint64_t t = start_ticket; t < end_ticket && write_ok; ++t) {
        RingLogEntry entry{};
        if (!TryReadSlot(t, entry)) {
            continue;
        }
        if (!have_base) {
            base_qpc = entry.qpc_ticks;
            have_base = true;
        }
        const uint64_t delta_ticks = entry.qpc_ticks >= base_qpc ? (entry.qpc_ticks - base_qpc) : 0ULL;
        uint64_t whole_ms = 0;
        uint64_t frac_centis = 0;
        if (qpc_freq > 0ULL) {
            const uint64_t secs = delta_ticks / qpc_freq;
            const uint64_t rem  = delta_ticks % qpc_freq;
            const uint64_t centis_rem = (rem * 100000ULL) / qpc_freq;
            const uint64_t total_centis = secs * 100000ULL + centis_rem;
            whole_ms    = total_centis / 100ULL;
            frac_centis = total_centis % 100ULL;
        }

        const int len = _snprintf_s(
            line,
            sizeof(line),
            _TRUNCATE,
            "[%06llu][+%6llu.%02llums][T:%05lu][%s][%s] %s\r\n",
            static_cast<unsigned long long>(entry.seq),
            static_cast<unsigned long long>(whole_ms),
            static_cast<unsigned long long>(frac_centis),
            static_cast<unsigned long>(entry.tid),
            LevelToTag(entry.level),
            entry.tag,
            entry.msg);
        if (len > 0) {
            write_ok = write_all(line, static_cast<size_t>(len));
        }
    }

    if (write_ok) {
        (void)::FlushFileBuffers(h.Get());
    }
    h.Reset();

    if (write_ok && max_retained_files > 0) {
        PruneOldLogFilesStack(path, max_retained_files);
    }
    return write_ok;
}

} // namespace sr::platform
