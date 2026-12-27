#include "topology/process_identity.hpp"

#include <charconv>
#include <cwchar>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winver.h>

#include "internal/com_runtime.hpp"
#include "internal/rt_assert.hpp"
#include "sr_audio/types.hpp"

namespace sr::audio::topology {

namespace {

constexpr size_t kMaxPidCacheEntries     = 128u;
constexpr size_t kMaxVersionCacheEntries = 128u;

using PfnGetApplicationUserModelId = LONG(WINAPI*)(HANDLE, UINT32*, PWSTR);

PfnGetApplicationUserModelId GetAumidProc() noexcept {
    static PfnGetApplicationUserModelId cached = []() noexcept -> PfnGetApplicationUserModelId {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (!k32) {
            return nullptr;
        }
        return reinterpret_cast<PfnGetApplicationUserModelId>(
            GetProcAddress(k32, "GetApplicationUserModelId"));
    }();
    return cached;
}

void AppendUint32Wide(std::wstring& dst, uint32_t val) noexcept {
    char buf[16]{};
    auto res = std::to_chars(buf, buf + sizeof(buf), val);
    for (const char* p = buf; p < res.ptr; ++p) {
        dst.push_back(static_cast<wchar_t>(*p));
    }
}

void AppendHex16Wide(std::wstring& dst, uint16_t val) noexcept {
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    dst.push_back(kHex[(val >> 12u) & 0xFu]);
    dst.push_back(kHex[(val >> 8u) & 0xFu]);
    dst.push_back(kHex[(val >> 4u) & 0xFu]);
    dst.push_back(kHex[val & 0xFu]);
}

std::wstring_view TrimWide(std::wstring_view s) noexcept {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'\r' || s.front() == L'\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n')) {
        s.remove_suffix(1);
    }
    return s;
}

std::wstring_view ExtractFileName(std::wstring_view full_path) noexcept {
    const size_t pos = full_path.find_last_of(L"\\/");
    return (pos == std::wstring_view::npos) ? full_path : full_path.substr(pos + 1);
}

std::wstring_view StripExeSuffix(std::wstring_view filename) noexcept {
    if (filename.size() > 4u && detail::WideEqualsInsensitive(filename.substr(filename.size() - 4u), L".exe")) {
        return filename.substr(0, filename.size() - 4u);
    }
    return filename;
}

bool IsSelfExcludedExecutable(std::wstring_view filename) noexcept {
    if (detail::WideEqualsInsensitive(filename, L"SonicRouteMini.exe") ||
        detail::WideEqualsInsensitive(filename, L"SonicRoute.exe"))
    {
        return true;
    }
    // Also exclude versioned portable binaries (e.g. SonicRoute-v2.20-x64.exe, SonicRouteMini-*.exe)
    constexpr std::wstring_view kPrefix = L"SonicRoute";
    if (filename.size() > kPrefix.size() &&
        detail::WideEqualsInsensitive(filename.substr(0, kPrefix.size()), kPrefix))
    {
        const wchar_t next = filename[kPrefix.size()];
        if (next == L'-' || next == L'_' || next == L' ' || next == L'.') {
            return true;
        }
    }
    return false;
}

bool QueryProcessImagePath(HANDLE proc, std::wstring& out_path) noexcept {
    out_path.clear();
    wchar_t stack_buf[512]{};
    DWORD len = static_cast<DWORD>(sizeof(stack_buf) / sizeof(stack_buf[0]));
    if (QueryFullProcessImageNameW(proc, 0, stack_buf, &len) && len > 0) {
        out_path.assign(stack_buf, len);
        return true;
    }

    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return false;
    }

    std::wstring heap_buf(4096u, L'\0');
    len = static_cast<DWORD>(heap_buf.size());
    if (QueryFullProcessImageNameW(proc, 0, heap_buf.data(), &len) && len > 0) {
        heap_buf.resize(len);
        out_path = std::move(heap_buf);
        return true;
    }
    return false;
}

bool QueryProcessAumid(HANDLE proc, std::wstring& out_aumid) noexcept {
    out_aumid.clear();
    auto fn = GetAumidProc();
    if (!fn) {
        return false;
    }

    wchar_t buf[256]{};
    UINT32 len = static_cast<UINT32>(sizeof(buf) / sizeof(buf[0]));
    LONG rc = fn(proc, &len, buf);
    if (rc == ERROR_INSUFFICIENT_BUFFER && len > 1u && len <= 1024u) {
        std::wstring dyn(len, L'\0');
        rc = fn(proc, &len, dyn.data());
        if (rc == ERROR_SUCCESS && len > 1u) {
            // Length includes null terminator
            size_t actual = static_cast<size_t>(len - 1u);
            while (actual > 0 && dyn[actual - 1u] == L'\0') {
                --actual;
            }
            dyn.resize(actual);
            if (!dyn.empty()) {
                out_aumid = std::move(dyn);
                return true;
            }
        }
        return false;
    }

    if (rc == ERROR_SUCCESS && len > 1u) {
        size_t actual = static_cast<size_t>(len - 1u);
        while (actual > 0 && buf[actual - 1u] == L'\0') {
            --actual;
        }
        if (actual > 0) {
            out_aumid.assign(buf, actual);
            return true;
        }
    }
    return false;
}

bool QueryVersionField(const void* ver_data, uint16_t lang, uint16_t cp, std::wstring_view field, std::wstring& out) noexcept {
    out.clear();
    std::wstring sub_block;
    sub_block.reserve(32u + field.size());
    sub_block.append(L"\\StringFileInfo\\");
    AppendHex16Wide(sub_block, lang);
    AppendHex16Wide(sub_block, cp);
    sub_block.push_back(L'\\');
    sub_block.append(field);

    LPWSTR value_ptr = nullptr;
    UINT value_len   = 0u;
    if (!VerQueryValueW(ver_data, sub_block.c_str(), reinterpret_cast<LPVOID*>(&value_ptr), &value_len) ||
        !value_ptr || value_len == 0u)
    {
        return false;
    }

    // value_len is in characters including trailing NUL
    size_t actual = static_cast<size_t>(value_len);
    while (actual > 0u && value_ptr[actual - 1u] == L'\0') {
        --actual;
    }
    const std::wstring_view trimmed = TrimWide(std::wstring_view(value_ptr, actual));
    if (trimmed.empty()) {
        return false;
    }

    if (trimmed[0] == L'@') {
        std::wstring resolved;
        if (detail::ResolveIndirectString(trimmed, resolved)) {
            const std::wstring_view r_trimmed = TrimWide(resolved);
            if (!r_trimmed.empty()) {
                out.assign(r_trimmed);
                return true;
            }
        }
        return false;
    }

    out.assign(trimmed);
    return true;
}

std::wstring ReadExeVersionFriendlyName(const std::wstring& exe_path) noexcept {
    if (exe_path.empty()) {
        return {};
    }

    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL | FILE_VER_GET_PREFETCHED, exe_path.c_str(), &dummy);
    if (size == 0u || size > 2u * 1024u * 1024u) {
        return {};
    }

    std::vector<uint8_t> ver_buf(size, 0u);
    if (!GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL | FILE_VER_GET_PREFETCHED, exe_path.c_str(), 0, size, ver_buf.data())) {
        return {};
    }

    struct LangCodePage {
        uint16_t lang;
        uint16_t codepage;
    };

    LangCodePage* translations = nullptr;
    UINT trans_bytes           = 0u;
    const bool has_trans =
        VerQueryValueW(ver_buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&translations), &trans_bytes) &&
        translations != nullptr && trans_bytes >= sizeof(LangCodePage);

    const size_t trans_count = has_trans ? (trans_bytes / sizeof(LangCodePage)) : 0u;
    std::wstring result;

    // Try FileDescription across translations, then ProductName
    for (int pass = 0; pass < 2; ++pass) {
        const std::wstring_view field = (pass == 0) ? L"FileDescription" : L"ProductName";

        for (size_t i = 0; i < trans_count && i < 8u; ++i) {
            if (QueryVersionField(ver_buf.data(), translations[i].lang, translations[i].codepage, field, result)) {
                return result;
            }
        }

        // Standard fallbacks (US English Unicode, US English ANSI, Neutral Unicode)
        static constexpr LangCodePage kFallbacks[] = {
            { 0x0409u, 0x04B0u },
            { 0x0409u, 0x04E4u },
            { 0x0000u, 0x04B0u },
        };
        for (const auto& fb : kFallbacks) {
            if (QueryVersionField(ver_buf.data(), fb.lang, fb.codepage, field, result)) {
                return result;
            }
        }
    }

    return {};
}

} // namespace

ProcessIdentityResolver::ProcessIdentityResolver() noexcept
    : self_pid_(GetCurrentProcessId())
{
    pid_cache_.reserve(32u);
    version_cache_.reserve(32u);
}

void ProcessIdentityResolver::ClearCaches() noexcept {
    pid_cache_.clear();
    version_cache_.clear();
}

bool ProcessIdentityResolver::IsSvchostBluetoothMonitor(
    std::wstring_view process_name,
    std::wstring_view session_identifier,
    std::wstring_view session_display_name) noexcept
{
    if (!detail::WideEqualsInsensitive(process_name, L"svchost")) {
        return false;
    }

    // Windows Listen-To / Bluetooth A2DP sink monitor binds its render session to
    // "\svchost.exe%b{<capture_endpoint_guid>}".
    if (detail::WideContainsInsensitive(session_identifier, L"\\svchost.exe%b{")) {
        return true;
    }

    // Bluetooth Audio Gateway / Hands-Free service sessions hosted in svchost
    if (detail::WideContainsInsensitive(session_display_name, L"bthagsvc") ||
        detail::WideContainsInsensitive(session_display_name, L"bthavctp") ||
        detail::WideContainsInsensitive(session_display_name, L"bluetooth"))
    {
        return true;
    }

    return false;
}

std::wstring ProcessIdentityResolver::LookupFriendlyNameFromExe(const std::wstring& exe_path, std::wstring_view stem) noexcept {
    const uint64_t path_hash = HashWideInsensitive(exe_path.c_str());
    for (size_t i = 0; i < version_cache_.size(); ++i) {
        if (version_cache_[i].path_hash == path_hash &&
            detail::WideEqualsInsensitive(version_cache_[i].exe_path, exe_path)) {
            // Promote hit to back (MRU) so long-lived desktop apps are not evicted by FIFO churn.
            if (i + 1u < version_cache_.size()) {
                VersionCacheEntry hit = std::move(version_cache_[i]);
                version_cache_.erase(version_cache_.begin() + static_cast<ptrdiff_t>(i));
                version_cache_.push_back(std::move(hit));
            }
            const auto& mru = version_cache_.back();
            return mru.friendly_name.empty() ? std::wstring(stem) : mru.friendly_name;
        }
    }

    std::wstring friendly = ReadExeVersionFriendlyName(exe_path);
    if (version_cache_.size() >= kMaxVersionCacheEntries) {
        version_cache_.erase(version_cache_.begin());
    }
    version_cache_.push_back(VersionCacheEntry{ path_hash, exe_path, friendly });

    return friendly.empty() ? std::wstring(stem) : friendly;
}

ProcessResolveStatus ProcessIdentityResolver::Resolve(uint32_t pid, ProcessInfo& out) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    out = ProcessInfo{};

    if (pid == 0u) {
        return ProcessResolveStatus::DeadOrInvalid;
    }
    if (pid == self_pid_) {
        return ProcessResolveStatus::Excluded;
    }

    detail::HandleGuard proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc.Valid()) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            // Alive Protected Process Light (PPL) or anti-cheat process: NEVER hide!
            out.pid                = pid;
            out.protected_fallback = true;
            out.app_identity_key   = L"ppl:";
            AppendUint32Wide(out.app_identity_key, pid);
            out.identity_hash      = HashWideInsensitive(out.app_identity_key.c_str());
            out.process_name       = L"Protected Process";
            out.display_name       = L"Protected Process";
            return ProcessResolveStatus::Alive;
        }
        // ERROR_INVALID_PARAMETER (dead/zombie) or other open failure -> filter out
        return ProcessResolveStatus::DeadOrInvalid;
    }

    // Reject exited zombie processes that still have lingering kernel handles.
    // NOTE: PROCESS_QUERY_LIMITED_INFORMATION grants GetExitCodeProcess (NOT SYNCHRONIZE/WaitForSingleObject!).
    DWORD exit_code = 0u;
    if (!GetExitCodeProcess(proc.Get(), &exit_code) || exit_code != STILL_ACTIVE) {
        return ProcessResolveStatus::DeadOrInvalid;
    }

    FILETIME create_ft{}, exit_ft{}, kernel_ft{}, user_ft{};
    uint64_t create_u64 = 0u;
    if (GetProcessTimes(proc.Get(), &create_ft, &exit_ft, &kernel_ft, &user_ft)) {
        create_u64 = (static_cast<uint64_t>(create_ft.dwHighDateTime) << 32u) |
                     static_cast<uint64_t>(create_ft.dwLowDateTime);
    }

    // Fast path: check (pid, process_create_ft) LRU cache (excluded processes are never inserted)
    if (create_u64 != 0u) {
        for (size_t i = 0; i < pid_cache_.size(); ++i) {
            if (pid_cache_[i].pid == pid && pid_cache_[i].process_create_ft == create_u64) {
                if (i + 1u < pid_cache_.size()) {
                    PidCacheEntry hit = std::move(pid_cache_[i]);
                    pid_cache_.erase(pid_cache_.begin() + static_cast<ptrdiff_t>(i));
                    pid_cache_.push_back(std::move(hit));
                }
                out = pid_cache_.back().info;
                return ProcessResolveStatus::Alive;
            }
        }
    }

    out.pid               = pid;
    out.process_create_ft = create_u64;

    std::wstring image_path;
    (void)QueryProcessImagePath(proc.Get(), image_path);

    const std::wstring_view filename = ExtractFileName(image_path);
    if (IsSelfExcludedExecutable(filename)) {
        return ProcessResolveStatus::Excluded;
    }

    out.exe_path = image_path;
    const std::wstring_view stem = StripExeSuffix(filename);
    if (!stem.empty()) {
        out.process_name.assign(stem);
    } else {
        out.process_name = L"pid:";
        AppendUint32Wide(out.process_name, pid);
    }

    // Prefer AUMID ("app:<AUMID>") for Packaged/Store/UWP apps, otherwise "exe:<FullPath>"
    std::wstring aumid;
    if (QueryProcessAumid(proc.Get(), aumid) && !aumid.empty()) {
        out.app_identity_key.reserve(4u + aumid.size());
        out.app_identity_key.assign(L"app:");
        out.app_identity_key.append(aumid);
    } else if (!out.exe_path.empty()) {
        out.app_identity_key.reserve(4u + out.exe_path.size());
        out.app_identity_key.assign(L"exe:");
        out.app_identity_key.append(out.exe_path);
    } else {
        out.app_identity_key.assign(L"pid:");
        AppendUint32Wide(out.app_identity_key, pid);
    }

    out.identity_hash = HashWideInsensitive(out.app_identity_key.c_str());
    out.display_name  = LookupFriendlyNameFromExe(out.exe_path, out.process_name);

    // Update PID cache
    if (create_u64 != 0u) {
        bool updated = false;
        for (auto& cached : pid_cache_) {
            if (cached.pid == pid) {
                cached.process_create_ft = create_u64;
                cached.info              = out;
                updated                  = true;
                break;
            }
        }
        if (!updated) {
            if (pid_cache_.size() >= kMaxPidCacheEntries) {
                pid_cache_.erase(pid_cache_.begin());
            }
            pid_cache_.push_back(PidCacheEntry{ pid, create_u64, out });
        }
    }

    return ProcessResolveStatus::Alive;
}

} // namespace sr::audio::topology
