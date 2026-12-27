#include "sr_platform/app_paths.hpp"

#include "sr_platform/atomic_file.hpp"
#include "sr_platform/win_raii.hpp"

#include <shlobj_core.h>

#include <cstdio>

namespace sr::platform {

namespace {

// Inline FOLDERID_LocalAppData ({F1B32785-6FBA-4FCF-9D55-7B8E7F157091}) to avoid uuid.lib linkage
inline constexpr GUID kFolderIdLocalAppData = {
    0xF1B32785u, 0x6FBAu, 0x4FCFu, {0x9Du, 0x55u, 0x7Bu, 0x8Eu, 0x7Fu, 0x15u, 0x70u, 0x91u}
};

bool IsAsciiAlpha(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

bool IsPathSep(wchar_t c) noexcept {
    return c == L'\\' || c == L'/';
}

std::wstring TrimWhitespace(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && (sv[start] == L' ' || sv[start] == L'\t' || sv[start] == L'\r' || sv[start] == L'\n')) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && (sv[end - 1] == L' ' || sv[end - 1] == L'\t' || sv[end - 1] == L'\r' || sv[end - 1] == L'\n')) {
        --end;
    }
    return std::wstring(sv.substr(start, end - start));
}

std::wstring NormalizeDirPath(std::wstring_view raw) {
    std::wstring out(raw);
    for (wchar_t& c : out) {
        if (c == L'/') c = L'\\';
    }
    // Strip trailing backslashes except root "C:\" or "\\?\C:\"
    while (out.size() > 3 && out.back() == L'\\') {
        if (out.size() == 7 && out.compare(0, 4, L"\\\\?\\") == 0 && out[5] == L':' && out[6] == L'\\') {
            break;
        }
        out.pop_back();
    }
    return out;
}

std::wstring JoinPath(std::wstring_view base, std::wstring_view leaf) {
    std::wstring out;
    out.reserve(base.size() + 1 + leaf.size());
    out.append(base);
    if (!out.empty() && out.back() != L'\\' && out.back() != L'/') {
        out.push_back(L'\\');
    }
    out.append(leaf);
    return out;
}

bool GetEnvVarWide(const wchar_t* name, std::wstring& out_val) {
    out_val.clear();
    const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return false; // Not set or empty
    }
    std::wstring buf(static_cast<size_t>(needed), L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, buf.data(), needed);
    if (written == 0 || written >= needed) {
        return false;
    }
    buf.resize(static_cast<size_t>(written));
    out_val = std::move(buf);
    return true;
}

bool ProbeDirectoryWritable(std::wstring_view dir) noexcept {
    try {
        LARGE_INTEGER qpc{};
        ::QueryPerformanceCounter(&qpc);
        wchar_t probe_name[96]{};
        _snwprintf_s(
            probe_name,
            std::size(probe_name),
            _TRUNCATE,
            L".sr_probe_%lu_%lld.tmp",
            static_cast<unsigned long>(::GetCurrentProcessId()),
            static_cast<long long>(qpc.QuadPart));

        const std::wstring probe_path = JoinPath(dir, probe_name);
        UniqueFileHandle h(::CreateFileW(
            probe_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr));
        return static_cast<bool>(h);
    } catch (...) {
        return false;
    }
}

std::wstring ResolveLocalAppDataDir() {
    UniqueCoTaskMem<wchar_t> known_path;
    const HRESULT hr = ::SHGetKnownFolderPath(kFolderIdLocalAppData, KF_FLAG_CREATE, nullptr, known_path.Put());
    if (SUCCEEDED(hr) && known_path && known_path.Get()[0] != L'\0') {
        return JoinPath(NormalizeDirPath(known_path.Get()), L"SonicRouteMini");
    }

    std::wstring env_local;
    if (GetEnvVarWide(L"LOCALAPPDATA", env_local)) {
        env_local = TrimWhitespace(env_local);
        if (IsAbsoluteWindowsPath(env_local)) {
            return JoinPath(NormalizeDirPath(env_local), L"SonicRouteMini");
        }
    }
    return {};
}

} // namespace

bool IsAbsoluteWindowsPath(std::wstring_view path) noexcept {
    if (path.size() < 3) {
        return false;
    }
    // Drive-absolute: "X:\..." or "X:/..."
    if (IsAsciiAlpha(path[0]) && path[1] == L':' && IsPathSep(path[2])) {
        return true;
    }
    // Extended-length: "\\?\X:\..." or "\\?\UNC\server\share"
    if (path.size() >= 7 && path[0] == L'\\' && path[1] == L'\\' && path[2] == L'?' && path[3] == L'\\') {
        if (IsAsciiAlpha(path[4]) && path[5] == L':' && path[6] == L'\\') {
            return true;
        }
        if (path.size() >= 10 &&
            (path[4] == L'U' || path[4] == L'u') &&
            (path[5] == L'N' || path[5] == L'n') &&
            (path[6] == L'C' || path[6] == L'c') &&
            path[7] == L'\\') {
            const size_t sep = path.find(L'\\', 8);
            return sep != std::wstring_view::npos && sep > 8 && sep + 1 < path.size();
        }
        return false;
    }
    // UNC: "\\server\share" or "//server/share"
    if (IsPathSep(path[0]) && IsPathSep(path[1]) && !IsPathSep(path[2])) {
        size_t i = 2;
        while (i < path.size() && !IsPathSep(path[i])) {
            ++i;
        }
        if (i + 1 >= path.size()) {
            return false;
        }
        return !IsPathSep(path[i + 1]);
    }
    return false;
}

std::wstring GetCurrentExecutablePath() {
    DWORD cap = MAX_PATH;
    while (cap <= 32768u) {
        std::wstring buf(static_cast<size_t>(cap), L'\0');
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), cap);
        if (len == 0) {
            return {};
        }
        if (len < cap) {
            buf.resize(static_cast<size_t>(len));
            return buf;
        }
        cap *= 2u;
    }
    return {};
}

bool ResolveAppPaths(AppPaths& out) {
    out = AppPaths{};
    out.exe_path = GetCurrentExecutablePath();
    if (out.exe_path.empty()) {
        return false;
    }

    const size_t last_sep = out.exe_path.find_last_of(L"\\/");
    if (last_sep == std::wstring::npos) {
        return false;
    }
    out.exe_dir = NormalizeDirPath(
        (last_sep == 2 && out.exe_path[1] == L':')
            ? std::wstring_view(out.exe_path).substr(0, 3)
            : std::wstring_view(out.exe_path).substr(0, last_sep));

    // Precedence 1: SONICROUTE_MINI_DATA_DIR (must be absolute if set, else fail)
    std::wstring env_dir;
    if (GetEnvVarWide(L"SONICROUTE_MINI_DATA_DIR", env_dir)) {
        env_dir = TrimWhitespace(env_dir);
        if (!env_dir.empty()) {
            if (!IsAbsoluteWindowsPath(env_dir)) {
                return false;
            }
            out.data_dir = NormalizeDirPath(env_dir);
            if (!EnsureDirectoryExists(out.data_dir)) {
                return false;
            }
            out.mode = DataDirMode::EnvOverride;
            out.config_path = JoinPath(out.data_dir, L"config.json");
            out.logs_dir    = JoinPath(out.data_dir, L"logs");
            out.crashes_dir = JoinPath(out.data_dir, L"crashes");
            return true;
        }
    }

    // Precedence 2: Portable mode (<exe_dir>\portable.flag OR <exe_dir>\config.json with write-probe)
    const bool has_portable_marker =
        FileExists(JoinPath(out.exe_dir, L"portable.flag")) ||
        FileExists(JoinPath(out.exe_dir, L"config.json"));
    if (has_portable_marker && ProbeDirectoryWritable(out.exe_dir)) {
        out.mode        = DataDirMode::Portable;
        out.data_dir    = out.exe_dir;
        out.config_path = JoinPath(out.data_dir, L"config.json");
        out.logs_dir    = JoinPath(out.data_dir, L"logs");
        out.crashes_dir = JoinPath(out.data_dir, L"crashes");
        return true;
    }

    // Precedence 3: %LocalAppData%\SonicRouteMini
    out.data_dir = ResolveLocalAppDataDir();
    if (out.data_dir.empty() || !EnsureDirectoryExists(out.data_dir)) {
        return false;
    }
    out.mode        = DataDirMode::LocalAppData;
    out.config_path = JoinPath(out.data_dir, L"config.json");
    out.logs_dir    = JoinPath(out.data_dir, L"logs");
    out.crashes_dir = JoinPath(out.data_dir, L"crashes");
    return true;
}

} // namespace sr::platform
