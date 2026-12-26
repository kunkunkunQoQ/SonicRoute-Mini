#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <hstring.h>
#include <inspectable.h>

#include "sr_audio/types.hpp"

namespace sr::audio::detail {

// Event context GUID stamped on every volume/mute write to break WASAPI echo loops:
// {2CF052AA-46C6-4158-AEF3-C279D17FBC22}
inline constexpr GUID kSonicRouteEventContextGuid = {
    0x2cf052aau, 0x46c6u, 0x4158u,
    { 0xaeu, 0xf3u, 0xc2u, 0x79u, 0xd1u, 0x7fu, 0xbcu, 0x22u }
};

enum class RoInitMode : int {
    SingleThreaded = 0, // RO_INIT_SINGLETHREADED
    MultiThreaded  = 1, // RO_INIT_MULTITHREADED
};

// Dynamic combase.dll wrappers (loaded with LOAD_LIBRARY_SEARCH_SYSTEM32)
HRESULT RoInitializeDynamic(RoInitMode mode) noexcept;
void    RoUninitializeDynamic() noexcept;
HRESULT RoGetActivationFactoryDynamic(HSTRING activatable_class_id, REFIID iid, void** factory) noexcept;
HRESULT WindowsCreateStringDynamic(const wchar_t* source, uint32_t length, HSTRING* out_string) noexcept;
HRESULT WindowsDeleteStringDynamic(HSTRING str) noexcept;
const wchar_t* WindowsGetStringRawBufferDynamic(HSTRING str, uint32_t* out_length) noexcept;

// RAII wrapper for WinRT HSTRING (zero static combase import)
class HStringGuard {
public:
    HStringGuard() noexcept = default;
    HStringGuard(const HStringGuard&) = delete;
    HStringGuard& operator=(const HStringGuard&) = delete;

    HStringGuard(HStringGuard&& other) noexcept : str_(other.str_) {
        other.str_ = nullptr;
    }

    HStringGuard& operator=(HStringGuard&& other) noexcept {
        if (this != &other) {
            Reset();
            str_       = other.str_;
            other.str_ = nullptr;
        }
        return *this;
    }

    ~HStringGuard() noexcept {
        Reset();
    }

    HRESULT Assign(std::wstring_view text) noexcept {
        Reset();
        if (text.empty()) {
            return S_OK; // Null HSTRING represents empty string in WinRT
        }
        return WindowsCreateStringDynamic(text.data(), static_cast<uint32_t>(text.size()), &str_);
    }

    void Reset() noexcept {
        if (str_) {
            (void)WindowsDeleteStringDynamic(str_);
            str_ = nullptr;
        }
    }

    [[nodiscard]] HSTRING  Get() const noexcept { return str_; }
    [[nodiscard]] HSTRING* Put() noexcept {
        Reset();
        return &str_;
    }

    [[nodiscard]] std::wstring_view View() const noexcept {
        if (!str_) {
            return {};
        }
        uint32_t len = 0;
        const wchar_t* buf = WindowsGetStringRawBufferDynamic(str_, &len);
        if (!buf || len == 0) {
            return {};
        }
        return std::wstring_view(buf, len);
    }

private:
    HSTRING str_ = nullptr;
};

// RAII guard around RoInitialize / RoUninitialize
class RoInitGuard {
public:
    RoInitGuard() noexcept = default;
    RoInitGuard(const RoInitGuard&) = delete;
    RoInitGuard& operator=(const RoInitGuard&) = delete;

    ~RoInitGuard() noexcept {
        Reset();
    }

    HRESULT Init(RoInitMode mode) noexcept {
        Reset();
        const HRESULT hr = RoInitializeDynamic(mode);
        if (SUCCEEDED(hr)) {
            initialized_ = true;
        }
        return hr;
    }

    void Reset() noexcept {
        if (initialized_) {
            RoUninitializeDynamic();
            initialized_ = false;
        }
    }

    [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }

private:
    bool initialized_ = false;
};

// RAII guard for CoIncrementMTAUsage / CoDecrementMTAUsage
class MtaUsageGuard {
public:
    MtaUsageGuard() noexcept = default;
    MtaUsageGuard(const MtaUsageGuard&) = delete;
    MtaUsageGuard& operator=(const MtaUsageGuard&) = delete;

    MtaUsageGuard(MtaUsageGuard&& other) noexcept : cookie_(other.cookie_) {
        other.cookie_ = nullptr;
    }

    MtaUsageGuard& operator=(MtaUsageGuard&& other) noexcept {
        if (this != &other) {
            Reset();
            cookie_       = other.cookie_;
            other.cookie_ = nullptr;
        }
        return *this;
    }

    ~MtaUsageGuard() noexcept {
        Reset();
    }

    HRESULT Acquire() noexcept;
    void    Reset() noexcept;
    [[nodiscard]] bool IsHeld() const noexcept { return cookie_ != nullptr; }

private:
    void* cookie_ = nullptr;
};

// Cached OS build number via ntdll.dll!RtlGetVersion
uint32_t QueryOsBuildNumber() noexcept;

// Demand-loaded shlwapi.dll!SHLoadIndirectString (ONLY loads shlwapi if input starts with '@')
bool ResolveIndirectString(std::wstring_view input, std::wstring& out) noexcept;

// Lightweight RAII for CoTaskMemAlloc strings
class CoTaskMemWideGuard {
public:
    CoTaskMemWideGuard() noexcept = default;
    CoTaskMemWideGuard(const CoTaskMemWideGuard&) = delete;
    CoTaskMemWideGuard& operator=(const CoTaskMemWideGuard&) = delete;

    ~CoTaskMemWideGuard() noexcept {
        Reset();
    }

    void Reset() noexcept {
        if (ptr_) {
            CoTaskMemFree(ptr_);
            ptr_ = nullptr;
        }
    }

    [[nodiscard]] LPWSTR* Put() noexcept {
        Reset();
        return &ptr_;
    }

    [[nodiscard]] const wchar_t* Get() const noexcept { return ptr_; }
    [[nodiscard]] bool Empty() const noexcept { return !ptr_ || ptr_[0] == L'\0'; }

private:
    LPWSTR ptr_ = nullptr;
};

// Lightweight RAII for Win32 HANDLE
class HandleGuard {
public:
    HandleGuard() noexcept = default;
    explicit HandleGuard(HANDLE h) noexcept : handle_(h) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;

    HandleGuard(HandleGuard&& other) noexcept : handle_(other.handle_) {
        other.handle_ = nullptr;
    }

    HandleGuard& operator=(HandleGuard&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_       = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    ~HandleGuard() noexcept {
        Reset();
    }

    void Reset(HANDLE h = nullptr) noexcept {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = h;
    }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] bool   Valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

// Fast ASCII-case-insensitive wide helpers (zero <locale> bloat)
inline wchar_t FoldAsciiWide(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

bool WideEqualsInsensitive(std::wstring_view a, std::wstring_view b) noexcept;
bool WideStartsWithInsensitive(std::wstring_view text, std::wstring_view prefix) noexcept;
bool WideContainsInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept;

// HRESULT classification helpers
bool   IsAudioServiceFault(HRESULT hr) noexcept;
Status StatusFromHResult(HRESULT hr) noexcept;

} // namespace sr::audio::detail
