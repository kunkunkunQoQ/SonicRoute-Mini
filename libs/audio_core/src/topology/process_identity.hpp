#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sr::audio::topology {

enum class ProcessResolveStatus : uint8_t {
    Alive = 0,
    DeadOrInvalid,
    Excluded,
};

struct ProcessInfo {
    uint32_t     pid                = 0;
    uint64_t     process_create_ft  = 0;
    uint64_t     identity_hash      = 0;
    std::wstring app_identity_key;  // "app:<AUMID>", "exe:<FullPath>", or "ppl:<PID>"
    std::wstring exe_path;          // Full Win32 image path (empty on PPL fallback)
    std::wstring process_name;      // Image stem without ".exe"
    std::wstring display_name;      // FileDescription / ProductName / stem
    bool         protected_fallback = false;
};

// Resolves process identity, creation FILETIME, AUMID, and cached version info.
// Owned exclusively by the MTA audio worker thread (no internal locking needed).
class ProcessIdentityResolver {
public:
    ProcessIdentityResolver() noexcept;
    ~ProcessIdentityResolver() noexcept = default;
    ProcessIdentityResolver(const ProcessIdentityResolver&) = delete;
    ProcessIdentityResolver& operator=(const ProcessIdentityResolver&) = delete;

    ProcessResolveStatus Resolve(uint32_t pid, ProcessInfo& out) noexcept;

    // Returns true if the session is Windows' svchost Bluetooth / Listen-To monitor
    static bool IsSvchostBluetoothMonitor(
        std::wstring_view process_name,
        std::wstring_view session_identifier,
        std::wstring_view session_display_name) noexcept;

    void ClearCaches() noexcept;

private:
    struct PidCacheEntry {
        uint32_t    pid               = 0;
        uint64_t    process_create_ft = 0;
        ProcessInfo info;
    };

    struct VersionCacheEntry {
        uint64_t     path_hash = 0;
        std::wstring exe_path;
        std::wstring friendly_name;
    };

    std::wstring LookupFriendlyNameFromExe(const std::wstring& exe_path, std::wstring_view stem) noexcept;

    uint32_t                       self_pid_ = 0;
    std::vector<PidCacheEntry>     pid_cache_;
    std::vector<VersionCacheEntry> version_cache_;
};

} // namespace sr::audio::topology
