#include "policy/audio_policy_config.hpp"

#include "internal/com_runtime.hpp"
#include "internal/rt_assert.hpp"

namespace sr::audio::policy {

namespace {

inline constexpr std::wstring_view kRuntimeClassName = L"Windows.Media.Internal.AudioPolicyConfig";
inline constexpr std::wstring_view kSwdPrefix        = L"\\\\?\\SWD#MMDEVAPI#";
inline constexpr std::wstring_view kRenderSuffix     = L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
inline constexpr std::wstring_view kCaptureSuffix    = L"#{2eef81be-33fa-4800-9670-1cd474972c3f}";

constexpr EDataFlow ToEDataFlow(DataFlow flow) noexcept {
    return (flow == DataFlow::Capture) ? eCapture : eRender;
}

} // namespace

std::wstring PackDeviceId(std::wstring_view short_or_packed_id, DataFlow flow) noexcept {
    if (short_or_packed_id.empty()) {
        return {};
    }
    if (detail::WideStartsWithInsensitive(short_or_packed_id, kSwdPrefix)) {
        return std::wstring(short_or_packed_id);
    }

    const std::wstring_view suffix = (flow == DataFlow::Capture) ? kCaptureSuffix : kRenderSuffix;
    std::wstring packed;
    packed.reserve(kSwdPrefix.size() + short_or_packed_id.size() + suffix.size());
    packed.append(kSwdPrefix);
    packed.append(short_or_packed_id);
    packed.append(suffix);
    return packed;
}

std::wstring UnpackDeviceId(std::wstring_view packed_or_short_id) noexcept {
    if (packed_or_short_id.empty()) {
        return {};
    }
    if (!detail::WideStartsWithInsensitive(packed_or_short_id, kSwdPrefix)) {
        return std::wstring(packed_or_short_id);
    }

    const std::wstring_view tail = packed_or_short_id.substr(kSwdPrefix.size());
    const size_t hash_pos = tail.find(L'#');
    if (hash_pos == std::wstring_view::npos) {
        return std::wstring(tail);
    }
    return std::wstring(tail.substr(0, hash_pos));
}

HRESULT AudioPolicyConfig::EnsureInitialized() noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (factory_) {
        return S_OK;
    }
    if (init_permanently_failed_) {
        return cached_init_hr_;
    }

    detail::HStringGuard class_id;
    HRESULT hr = class_id.Assign(kRuntimeClassName);
    if (FAILED(hr)) {
        return hr;
    }

    const uint32_t build = detail::QueryOsBuildNumber();
    const bool prefer_win11 = (build >= 22000u);
    const GUID first_iid  = prefer_win11 ? kIidAudioPolicyConfigWin11 : kIidAudioPolicyConfigWin10;
    const GUID second_iid = prefer_win11 ? kIidAudioPolicyConfigWin10 : kIidAudioPolicyConfigWin11;

    hr = detail::RoGetActivationFactoryDynamic(class_id.Get(), first_iid, factory_.PutVoid());
    if (hr == E_NOINTERFACE) {
        factory_.Reset();
        hr = detail::RoGetActivationFactoryDynamic(class_id.Get(), second_iid, factory_.PutVoid());
    }
    if (FAILED(hr)) {
        factory_.Reset();
        if (hr == E_NOINTERFACE || hr == REGDB_E_CLASSNOTREG) {
            init_permanently_failed_ = true;
            cached_init_hr_          = hr;
        }
    }
    return hr;
}

void AudioPolicyConfig::Reset() noexcept {
    factory_.Reset();
    init_permanently_failed_ = false;
    cached_init_hr_          = S_OK;
}

HRESULT AudioPolicyConfig::ReadRawRole(uint32_t pid, EDataFlow eflow, ERole role, std::wstring& out_packed) noexcept {
    out_packed.clear();
    if (!factory_) {
        return E_POINTER;
    }

    detail::HStringGuard value;
    const HRESULT hr = factory_->GetPersistedDefaultAudioEndpoint(pid, eflow, role, value.Put());
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
        return S_OK;
    }
    if (FAILED(hr)) {
        if (detail::IsAudioServiceFault(hr)) {
            Reset();
        }
        return hr;
    }

    const std::wstring_view view = value.View();
    if (!view.empty()) {
        out_packed.assign(view);
    }
    return S_OK;
}

HRESULT AudioPolicyConfig::GetPersistedEndpoint(uint32_t pid, DataFlow flow, std::wstring& out_short_id) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    out_short_id.clear();
    if (pid == 0u) {
        return S_OK;
    }

    HRESULT hr = EnsureInitialized();
    if (FAILED(hr)) {
        return hr;
    }

    const EDataFlow eflow = ToEDataFlow(flow);
    std::wstring raw;
    hr = ReadRawRole(pid, eflow, eMultimedia, raw);
    if (FAILED(hr)) {
        return hr;
    }

    if (raw.empty()) {
        hr = ReadRawRole(pid, eflow, eConsole, raw);
        if (FAILED(hr)) {
            return hr;
        }
    }

    if (!raw.empty()) {
        out_short_id = UnpackDeviceId(raw);
    }
    return S_OK;
}

HRESULT AudioPolicyConfig::SetPersistedEndpoint(uint32_t pid, DataFlow flow, std::wstring_view short_device_id) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (pid == 0u) {
        return E_INVALIDARG;
    }

    HRESULT hr = EnsureInitialized();
    if (FAILED(hr)) {
        return hr;
    }

    const EDataFlow eflow = ToEDataFlow(flow);

    // Snapshot previous eMultimedia route for rollback if the second role write fails
    std::wstring prev_multimedia;
    hr = ReadRawRole(pid, eflow, eMultimedia, prev_multimedia);
    if (FAILED(hr)) {
        // The rollback value is unknown. On a service fault ReadRawRole also dropped factory_.
        return hr;
    }

    const std::wstring packed = PackDeviceId(short_device_id, flow);
    detail::HStringGuard target_hstr;
    hr = target_hstr.Assign(packed);
    if (FAILED(hr)) {
        return hr;
    }

    // Step 1: Write eMultimedia role
    hr = factory_->SetPersistedDefaultAudioEndpoint(pid, eflow, eMultimedia, target_hstr.Get());
    if (FAILED(hr)) {
        if (detail::IsAudioServiceFault(hr)) {
            Reset();
        }
        return hr;
    }

    // Step 2: Write eConsole role; roll back eMultimedia on failure
    const HRESULT hr_console = factory_->SetPersistedDefaultAudioEndpoint(pid, eflow, eConsole, target_hstr.Get());
    if (FAILED(hr_console)) {
        if (detail::IsAudioServiceFault(hr_console)) {
            Reset();
        } else {
            detail::HStringGuard rollback_hstr;
            if (SUCCEEDED(rollback_hstr.Assign(prev_multimedia))) {
                (void)factory_->SetPersistedDefaultAudioEndpoint(pid, eflow, eMultimedia, rollback_hstr.Get());
            }
        }
        return hr_console;
    }

    return S_OK;
}

HRESULT AudioPolicyConfig::ResetAllPersistedEndpoints(const uint32_t* active_pids, size_t pid_count) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    HRESULT hr = EnsureInitialized();
    if (FAILED(hr)) {
        return hr;
    }

    hr = factory_->ClearAllPersistedApplicationDefaultEndpoints();
    if (SUCCEEDED(hr)) {
        return S_OK;
    }

    if (detail::IsAudioServiceFault(hr)) {
        Reset();
        if (FAILED(EnsureInitialized())) {
            return hr;
        }
        hr = factory_->ClearAllPersistedApplicationDefaultEndpoints();
        if (SUCCEEDED(hr)) {
            return S_OK;
        }
        if (detail::IsAudioServiceFault(hr)) {
            Reset();
            return hr;
        }
    }

    // Fallback: iterate active PIDs and clear Render + Capture individually
    if (!active_pids || pid_count == 0u) {
        return hr;
    }

    HRESULT first_err = S_OK;
    bool any_cleared  = false;
    for (size_t i = 0; i < pid_count; ++i) {
        const uint32_t pid = active_pids[i];
        if (pid == 0u) {
            continue;
        }
        const HRESULT hr_r = SetPersistedEndpoint(pid, DataFlow::Render, {});
        if (SUCCEEDED(hr_r)) {
            any_cleared = true;
        } else if (SUCCEEDED(first_err)) {
            first_err = hr_r;
        }

        const HRESULT hr_c = SetPersistedEndpoint(pid, DataFlow::Capture, {});
        if (SUCCEEDED(hr_c)) {
            any_cleared = true;
        } else if (SUCCEEDED(first_err)) {
            first_err = hr_c;
        }
    }

    // The fallback only covers live processes. It cannot confirm a global reset.
    return any_cleared ? S_FALSE : (FAILED(first_err) ? first_err : hr);
}

} // namespace sr::audio::policy
