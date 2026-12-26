#include "internal/com_runtime.hpp"
#include "internal/rt_assert.hpp"

#include <atomic>
#include <audioclient.h>

namespace sr::audio::detail {

namespace {

thread_local bool g_rt_hot_path = false;

using PfnRoInitialize               = HRESULT(WINAPI*)(int);
using PfnRoUninitialize             = void(WINAPI*)();
using PfnRoGetActivationFactory     = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
using PfnWindowsCreateString        = HRESULT(WINAPI*)(const wchar_t*, UINT32, HSTRING*);
using PfnWindowsDeleteString        = HRESULT(WINAPI*)(HSTRING);
using PfnWindowsGetStringRawBuffer  = const wchar_t*(WINAPI*)(HSTRING, UINT32*);
using PfnCoIncrementMTAUsage        = HRESULT(WINAPI*)(void**);
using PfnCoDecrementMTAUsage        = HRESULT(WINAPI*)(void*);
using PfnSHLoadIndirectString       = HRESULT(WINAPI*)(PCWSTR, PWSTR, UINT, void**);
using PfnRtlGetVersion              = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);

struct CombaseTable {
    HMODULE                      combase_mod   = nullptr;
    HMODULE                      ole32_mod     = nullptr;
    PfnRoInitialize              ro_init       = nullptr;
    PfnRoUninitialize            ro_uninit     = nullptr;
    PfnRoGetActivationFactory    ro_factory    = nullptr;
    PfnWindowsCreateString       win_create    = nullptr;
    PfnWindowsDeleteString       win_delete    = nullptr;
    PfnWindowsGetStringRawBuffer win_raw_buf   = nullptr;
    PfnCoIncrementMTAUsage       mta_inc       = nullptr;
    PfnCoDecrementMTAUsage       mta_dec       = nullptr;
};

INIT_ONCE    g_combase_once = INIT_ONCE_STATIC_INIT;
CombaseTable g_combase{};

BOOL CALLBACK InitCombaseOnce(PINIT_ONCE, PVOID, PVOID*) noexcept {
    HMODULE mod = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_combase.combase_mod = mod;
    if (mod) {
        g_combase.ro_init     = reinterpret_cast<PfnRoInitialize>(GetProcAddress(mod, "RoInitialize"));
        g_combase.ro_uninit   = reinterpret_cast<PfnRoUninitialize>(GetProcAddress(mod, "RoUninitialize"));
        g_combase.ro_factory  = reinterpret_cast<PfnRoGetActivationFactory>(GetProcAddress(mod, "RoGetActivationFactory"));
        g_combase.win_create  = reinterpret_cast<PfnWindowsCreateString>(GetProcAddress(mod, "WindowsCreateString"));
        g_combase.win_delete  = reinterpret_cast<PfnWindowsDeleteString>(GetProcAddress(mod, "WindowsDeleteString"));
        g_combase.win_raw_buf = reinterpret_cast<PfnWindowsGetStringRawBuffer>(GetProcAddress(mod, "WindowsGetStringRawBuffer"));
        g_combase.mta_inc     = reinterpret_cast<PfnCoIncrementMTAUsage>(GetProcAddress(mod, "CoIncrementMTAUsage"));
        g_combase.mta_dec     = reinterpret_cast<PfnCoDecrementMTAUsage>(GetProcAddress(mod, "CoDecrementMTAUsage"));
    }

    if (!g_combase.mta_inc || !g_combase.mta_dec) {
        HMODULE ole = LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        g_combase.ole32_mod = ole;
        if (ole) {
            if (!g_combase.mta_inc) {
                g_combase.mta_inc = reinterpret_cast<PfnCoIncrementMTAUsage>(GetProcAddress(ole, "CoIncrementMTAUsage"));
            }
            if (!g_combase.mta_dec) {
                g_combase.mta_dec = reinterpret_cast<PfnCoDecrementMTAUsage>(GetProcAddress(ole, "CoDecrementMTAUsage"));
            }
        }
    }
    return TRUE;
}

const CombaseTable& GetCombase() noexcept {
    (void)InitOnceExecuteOnce(&g_combase_once, InitCombaseOnce, nullptr, nullptr);
    return g_combase;
}

INIT_ONCE               g_shlwapi_once      = INIT_ONCE_STATIC_INIT;
PfnSHLoadIndirectString g_sh_load_indirect  = nullptr;

BOOL CALLBACK InitShlwapiOnce(PINIT_ONCE, PVOID, PVOID*) noexcept {
    HMODULE mod = LoadLibraryExW(L"shlwapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (mod) {
        g_sh_load_indirect = reinterpret_cast<PfnSHLoadIndirectString>(GetProcAddress(mod, "SHLoadIndirectString"));
    }
    return TRUE;
}

std::atomic<uint32_t> g_cached_os_build{0u};

} // namespace

bool IsRtAudioHotPath() noexcept {
    return g_rt_hot_path;
}

void SetRtAudioHotPath(bool active) noexcept {
    g_rt_hot_path = active;
}

HRESULT RoInitializeDynamic(RoInitMode mode) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    const auto& api = GetCombase();
    if (!api.ro_init) {
        return E_NOTIMPL;
    }
    return api.ro_init(static_cast<int>(mode));
}

void RoUninitializeDynamic() noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    const auto& api = GetCombase();
    if (api.ro_uninit) {
        api.ro_uninit();
    }
}

HRESULT RoGetActivationFactoryDynamic(HSTRING activatable_class_id, REFIID iid, void** factory) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (!factory) {
        return E_POINTER;
    }
    *factory = nullptr;
    const auto& api = GetCombase();
    if (!api.ro_factory) {
        return E_NOTIMPL;
    }
    return api.ro_factory(activatable_class_id, iid, factory);
}

HRESULT WindowsCreateStringDynamic(const wchar_t* source, uint32_t length, HSTRING* out_string) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (!out_string) {
        return E_POINTER;
    }
    *out_string = nullptr;
    const auto& api = GetCombase();
    if (!api.win_create) {
        return E_NOTIMPL;
    }
    return api.win_create(source, length, out_string);
}

HRESULT WindowsDeleteStringDynamic(HSTRING str) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (!str) {
        return S_OK;
    }
    const auto& api = GetCombase();
    if (!api.win_delete) {
        return E_NOTIMPL;
    }
    return api.win_delete(str);
}

const wchar_t* WindowsGetStringRawBufferDynamic(HSTRING str, uint32_t* out_length) noexcept {
    if (out_length) {
        *out_length = 0;
    }
    if (!str) {
        return L"";
    }
    const auto& api = GetCombase();
    if (!api.win_raw_buf) {
        return L"";
    }
    UINT32 len = 0;
    const wchar_t* ptr = api.win_raw_buf(str, &len);
    if (out_length) {
        *out_length = static_cast<uint32_t>(len);
    }
    return ptr ? ptr : L"";
}

HRESULT MtaUsageGuard::Acquire() noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    Reset();
    const auto& api = GetCombase();
    if (!api.mta_inc) {
        return E_NOTIMPL;
    }
    return api.mta_inc(&cookie_);
}

void MtaUsageGuard::Reset() noexcept {
    if (cookie_) {
        const auto& api = GetCombase();
        if (api.mta_dec) {
            (void)api.mta_dec(cookie_);
        }
        cookie_ = nullptr;
    }
}

uint32_t QueryOsBuildNumber() noexcept {
    uint32_t cached = g_cached_os_build.load(std::memory_order_relaxed);
    if (cached != 0u) {
        return cached;
    }

    uint32_t build = 0u;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto rtl_get_version = reinterpret_cast<PfnRtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (rtl_get_version) {
            RTL_OSVERSIONINFOW osvi{};
            osvi.dwOSVersionInfoSize = sizeof(osvi);
            if (rtl_get_version(&osvi) == 0) {
                build = static_cast<uint32_t>(osvi.dwBuildNumber);
            }
        }
    }

    if (build != 0u) {
        g_cached_os_build.store(build, std::memory_order_relaxed);
    }
    return build;
}

bool ResolveIndirectString(std::wstring_view input, std::wstring& out) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    out.clear();
    if (input.empty() || input[0] != L'@') {
        return false;
    }

    // Demand-load shlwapi.dll ONLY when an '@' indirect string is actually encountered
    (void)InitOnceExecuteOnce(&g_shlwapi_once, InitShlwapiOnce, nullptr, nullptr);
    if (!g_sh_load_indirect) {
        return false;
    }

    std::wstring src(input);
    wchar_t buf[512]{};
    const HRESULT hr = g_sh_load_indirect(src.c_str(), buf, static_cast<UINT>(sizeof(buf) / sizeof(buf[0])), nullptr);
    if (FAILED(hr) || buf[0] == L'\0') {
        return false;
    }

    out.assign(buf);
    return true;
}

bool WideEqualsInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (FoldAsciiWide(a[i]) != FoldAsciiWide(b[i])) {
            return false;
        }
    }
    return true;
}

bool WideStartsWithInsensitive(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (FoldAsciiWide(text[i]) != FoldAsciiWide(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool WideContainsInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (FoldAsciiWide(haystack[i + j]) != FoldAsciiWide(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool IsAudioServiceFault(HRESULT hr) noexcept {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED ||
           hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
           hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
           hr == RPC_E_DISCONNECTED ||
           hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE) ||
           hr == HRESULT_FROM_WIN32(RPC_S_CALL_FAILED);
}

Status StatusFromHResult(HRESULT hr) noexcept {
    if (SUCCEEDED(hr)) {
        return Status::Ok;
    }
    if (hr == E_INVALIDARG || hr == E_POINTER) {
        return Status::InvalidArg;
    }
    if (hr == E_NOTIMPL || hr == E_NOINTERFACE) {
        return Status::NotSupported;
    }
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || hr == AUDCLNT_E_DEVICE_INVALIDATED) {
        return Status::DeviceNotFound;
    }
    if (hr == AUDCLNT_E_DEVICE_IN_USE) {
        return Status::Busy;
    }
    return Status::ComFailure;
}

} // namespace sr::audio::detail
