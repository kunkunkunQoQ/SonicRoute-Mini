#pragma once

#include <cstddef>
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
#include <mmdeviceapi.h>

#include "internal/com_ptr.hpp"
#include "sr_audio/types.hpp"

namespace sr::audio::policy {

// Win10 2004-22H2 IID: {2A59116D-6C4F-45E0-A74F-707E3FEF9258}
inline constexpr GUID kIidAudioPolicyConfigWin10 = {
    0x2a59116du, 0x6c4fu, 0x45e0u,
    { 0xa7u, 0x4fu, 0x70u, 0x7eu, 0x3fu, 0xefu, 0x92u, 0x58u }
};

// Win11 (build >= 22000) IID: {AB3D4648-E242-459F-B02F-541C70306324}
inline constexpr GUID kIidAudioPolicyConfigWin11 = {
    0xab3d4648u, 0xe242u, 0x459fu,
    { 0xb0u, 0x2fu, 0x54u, 0x1cu, 0x70u, 0x30u, 0x63u, 0x24u }
};

// Undocumented WinRT factory interface Windows.Media.Internal.AudioPolicyConfig
// VTable layout:
//   0..2   IUnknown
//   3..5   IInspectable
//   6..24  19 undocumented slots
//   25     SetPersistedDefaultAudioEndpoint
//   26     GetPersistedDefaultAudioEndpoint
//   27     ClearAllPersistedApplicationDefaultEndpoints
struct IAudioPolicyConfigFactory : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE _Pad06() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad07() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad08() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad09() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad10() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad11() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad12() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad13() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad14() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad15() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad16() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad17() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad18() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad19() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad20() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad21() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad22() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad23() = 0;
    virtual HRESULT STDMETHODCALLTYPE _Pad24() = 0;

    virtual HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(
        UINT32    processId,
        EDataFlow flow,
        ERole     role,
        HSTRING   deviceId) = 0;

    virtual HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(
        UINT32    processId,
        EDataFlow flow,
        ERole     role,
        HSTRING*  deviceId) = 0;

    virtual HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() = 0;
};

// SWD#MMDEVAPI device ID packing/unpacking helpers
std::wstring PackDeviceId(std::wstring_view short_or_packed_id, DataFlow flow) noexcept;
std::wstring UnpackDeviceId(std::wstring_view packed_or_short_id) noexcept;

// Per-application persisted audio endpoint routing client (MTA worker thread only)
class AudioPolicyConfig {
public:
    AudioPolicyConfig() noexcept = default;
    explicit AudioPolicyConfig(IAudioPolicyConfigFactory* factory) noexcept : factory_(factory) {}
    ~AudioPolicyConfig() noexcept = default;
    AudioPolicyConfig(const AudioPolicyConfig&) = delete;
    AudioPolicyConfig& operator=(const AudioPolicyConfig&) = delete;

    HRESULT EnsureInitialized() noexcept;
    void    Reset() noexcept;
    [[nodiscard]] bool IsInitialized() const noexcept { return static_cast<bool>(factory_); }

    // Reads persisted endpoint short ID (empty == System Default)
    HRESULT GetPersistedEndpoint(uint32_t pid, DataFlow flow, std::wstring& out_short_id) noexcept;

    // Atomic dual-role write: eMultimedia then eConsole with rollback on failure.
    // Empty short_device_id resets PID to System Default.
    HRESULT SetPersistedEndpoint(uint32_t pid, DataFlow flow, std::wstring_view short_device_id) noexcept;

    // Clears all persisted application routes via slot 27, with per-PID fallback on failure.
    HRESULT ResetAllPersistedEndpoints(const uint32_t* active_pids, size_t pid_count) noexcept;

private:
    HRESULT ReadRawRole(uint32_t pid, EDataFlow eflow, ERole role, std::wstring& out_packed) noexcept;

    detail::ComPtr<IAudioPolicyConfigFactory> factory_;
    bool                                      init_permanently_failed_ = false;
    HRESULT                                   cached_init_hr_          = S_OK;
};

} // namespace sr::audio::policy
