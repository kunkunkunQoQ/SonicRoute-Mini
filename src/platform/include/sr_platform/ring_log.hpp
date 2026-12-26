#pragma once

#include <cstddef>
#include <cstdint>

namespace sr::platform {

inline constexpr size_t kRingLogCapacity   = 256;
inline constexpr size_t kRingLogEntryBytes = 192;

enum class LogLevel : uint8_t {
    Trace = 0,
    Debug = 1,
    Info  = 2,
    Warn  = 3,
    Error = 4,
    Fatal = 5,
};

struct RingLogEntry {
    uint64_t seq       = 0;
    uint64_t qpc_ticks = 0;
    uint32_t tid       = 0;
    LogLevel level     = LogLevel::Info;
    char     tag[16]{};
    char     msg[160]{};
};

// Lock-free, zero-heap-allocation write to 256 x 192 B static .bss ring buffer.
// Safe from real-time audio threads and crash handlers.
void Log(LogLevel level, const char* tag, const char* msg) noexcept;

// Stack-formatted convenience wrapper (zero heap alloc, max 155-byte formatted message).
void LogFmt(LogLevel level, const char* tag, const char* fmt, ...) noexcept;

// Zero-heap-allocation dump of the in-memory ring buffer to path, retaining at most
// max_retained_files (default 5) newest files matching the file's extension in the same directory.
[[nodiscard]] bool DumpToFile(const wchar_t* path, uint32_t max_retained_files = 5) noexcept;

// Copies up to max_entries most recent entries in chronological order (oldest -> newest).
[[nodiscard]] size_t CopyRingLogEntries(RingLogEntry* out_entries, size_t max_entries) noexcept;

// Total number of entries ever logged (monotonic counter).
[[nodiscard]] uint64_t RingLogTotalCount() noexcept;

// Resets the in-memory ring buffer (intended for unit tests).
void ClearRingLog() noexcept;

} // namespace sr::platform
