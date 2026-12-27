#include "sr_platform/autostart.hpp"

#include "sr_platform/app_paths.hpp"

namespace sr::platform {

namespace {

inline constexpr wchar_t kRunSubKey[]             = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t kStartupApprovedRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
inline constexpr wchar_t kRunValueName[]          = L"SonicRouteMini";

bool IsDisabledByStartupApproved() noexcept {
    BYTE data[16]{};
    DWORD bytes = sizeof(data);
    const LSTATUS st = ::RegGetValueW(
        HKEY_CURRENT_USER,
        kStartupApprovedRunKey,
        kRunValueName,
        RRF_RT_REG_BINARY,
        nullptr,
        data,
        &bytes);
    if (st != ERROR_SUCCESS || bytes < 1u) {
        return false;
    }
    // Windows 10/11 Task Manager / Settings sets odd first byte (e.g. 0x03) when disabled,
    // and even first byte (e.g. 0x02 / 0x06) when enabled.
    return (data[0] & 0x01u) != 0u;
}

void ClearStartupApprovedOverride() noexcept {
    UniqueRegKey key;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kStartupApprovedRunKey, 0, KEY_SET_VALUE, key.Put()) == ERROR_SUCCESS) {
        (void)::RegDeleteValueW(key.Get(), kRunValueName);
    }
}

std::wstring_view ExtractExePathFromCommandLine(std::wstring_view cmd) noexcept {
    while (!cmd.empty() && (cmd.front() == L' ' || cmd.front() == L'\t')) {
        cmd.remove_prefix(1);
    }
    if (cmd.empty()) {
        return {};
    }
    if (cmd.front() == L'"') {
        cmd.remove_prefix(1);
        const size_t end_quote = cmd.find(L'"');
        if (end_quote == std::wstring_view::npos) {
            return cmd;
        }
        return cmd.substr(0, end_quote);
    }
    const size_t space = cmd.find_first_of(L" \t");
    return space == std::wstring_view::npos ? cmd : cmd.substr(0, space);
}

} // namespace

std::wstring BuildAutostartCommandLine(std::wstring_view exe_path) {
    std::wstring cmd;
    cmd.reserve(exe_path.size() + 16);
    cmd.push_back(L'"');
    cmd.append(exe_path);
    cmd.append(L"\" --minimized");
    return cmd;
}

bool IsAutostartEnabled() noexcept {
    try {
        const std::wstring exe_path = GetCurrentExecutablePath();
        if (exe_path.empty()) {
            return false;
        }

        if (IsDisabledByStartupApproved()) {
            return false;
        }

        // RegGetValueW with RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ (without RRF_NOEXPAND)
        // automatically expands REG_EXPAND_SZ and guarantees NUL termination.
        DWORD bytes = 0;
        LSTATUS st = ::RegGetValueW(
            HKEY_CURRENT_USER,
            kRunSubKey,
            kRunValueName,
            RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
            nullptr,
            nullptr,
            &bytes);
        if (st != ERROR_SUCCESS || bytes < sizeof(wchar_t)) {
            return false;
        }

        std::wstring value(static_cast<size_t>(bytes / sizeof(wchar_t)) + 1u, L'\0');
        DWORD buf_bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
        st = ::RegGetValueW(
            HKEY_CURRENT_USER,
            kRunSubKey,
            kRunValueName,
            RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
            nullptr,
            value.data(),
            &buf_bytes);
        if (st != ERROR_SUCCESS) {
            return false;
        }

        const size_t chars = wcsnlen(value.c_str(), value.size());
        const std::wstring_view reg_exe = ExtractExePathFromCommandLine(std::wstring_view(value.data(), chars));
        if (reg_exe.empty()) {
            return false;
        }

        return ::CompareStringOrdinal(
                   reg_exe.data(),
                   static_cast<int>(reg_exe.size()),
                   exe_path.data(),
                   static_cast<int>(exe_path.size()),
                   TRUE) == CSTR_EQUAL;
    } catch (...) {
        return false;
    }
}

bool SetAutostartEnabled(bool enable, DWORD* out_win32_error) noexcept {
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    try {
        if (!enable) {
            UniqueRegKey key;
            const LSTATUS open_st = ::RegOpenKeyExW(
                HKEY_CURRENT_USER, kRunSubKey, 0, KEY_SET_VALUE, key.Put());
            if (open_st == ERROR_FILE_NOT_FOUND) {
                return true;
            }
            if (open_st != ERROR_SUCCESS) {
                if (out_win32_error) *out_win32_error = static_cast<DWORD>(open_st);
                return false;
            }
            const LSTATUS del_st = ::RegDeleteValueW(key.Get(), kRunValueName);
            if (del_st == ERROR_SUCCESS || del_st == ERROR_FILE_NOT_FOUND) {
                return true;
            }
            if (out_win32_error) *out_win32_error = static_cast<DWORD>(del_st);
            return false;
        }

        const std::wstring exe_path = GetCurrentExecutablePath();
        if (exe_path.empty()) {
            if (out_win32_error) *out_win32_error = ERROR_PATH_NOT_FOUND;
            return false;
        }

        const std::wstring cmd = BuildAutostartCommandLine(exe_path);
        UniqueRegKey key;
        const LSTATUS create_st = ::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kRunSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            key.Put(),
            nullptr);
        if (create_st != ERROR_SUCCESS) {
            if (out_win32_error) *out_win32_error = static_cast<DWORD>(create_st);
            return false;
        }

        const DWORD data_bytes = static_cast<DWORD>((cmd.size() + 1u) * sizeof(wchar_t));
        const LSTATUS set_st = ::RegSetValueExW(
            key.Get(),
            kRunValueName,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(cmd.c_str()),
            data_bytes);
        if (set_st != ERROR_SUCCESS) {
            if (out_win32_error) *out_win32_error = static_cast<DWORD>(set_st);
            return false;
        }
        ClearStartupApprovedOverride();
        return true;
    } catch (...) {
        if (out_win32_error) *out_win32_error = ERROR_OUTOFMEMORY;
        return false;
    }
}

} // namespace sr::platform
