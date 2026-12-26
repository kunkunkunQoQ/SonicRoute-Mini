#pragma once

#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>

#include "internal/com_ptr.hpp"
#include "sr_audio/types.hpp"

namespace sr::audio::policy {

// CLSID_PolicyConfigClient = {870AF99C-171D-4F9E-AF0D-E63DF40C2BC9}
inline constexpr GUID kClsidPolicyConfigClient = {
    0x870af99cu, 0x171du, 0x4f9eu,
    { 0xafu, 0x0du, 0xe6u, 0x3du, 0xf4u, 0x0cu, 0x2bu, 0xc9u }
};

// IID_IPolicyConfig = {F8679F50-850A-41CF-9C72-430F290290C8}
inline constexpr GUID kIidPolicyConfig = {
    0xf8679f50u, 0x850au, 0x41cfu,
    { 0x9cu, 0x72u, 0x43u, 0x0fu, 0x29u, 0x02u, 0x90u, 0xc8u }
};

// Undocumented IPolicyConfig raw COM interface
// VTable layout:
//   0..2   IUnknown
//   3..12  GetMixFormat .. SetPropertyValue (10 slots)
//   13     SetDefaultEndpoint(PCWSTR wszDeviceId, ERole role)
//   14     SetEndpointVisibility(PCWSTR wszDeviceId, INT bVisible)
struct IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE _Pad03_GetMixFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad04_GetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad05_ResetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad06_SetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad07_GetProcessingPeriod() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad08_SetProcessingPeriod() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad09_GetShareMode() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad10_SetShareMode() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad11_GetPropertyValue() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad12_SetPropertyValue() = 0;

    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR wszDeviceId, INT bVisible) = 0;
};

// System-wide default endpoint switcher with atomic role rollback
class PolicyConfig {
public:
    PolicyConfig() noexcept = default;
    ~PolicyConfig() noexcept = default;
    PolicyConfig(const PolicyConfig&) = delete;
    PolicyConfig& operator=(const PolicyConfig&) = delete;

    HRESULT EnsureInitialized() noexcept;
    void    Reset() noexcept;

    // Atomically sets eConsole then eMultimedia (and optionally eCommunications),
    // rolling back previously written roles if any step fails.
    HRESULT SetDefaultDeviceAtomic(
        IMMDeviceEnumerator* enumerator,
        std::wstring_view    device_id,
        DataFlow             flow,
        bool                 include_comms) noexcept;

private:
    detail::ComPtr<IPolicyConfig> policy_;
};

} // namespace sr::audio::policy
