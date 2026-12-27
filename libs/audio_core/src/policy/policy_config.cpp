#include "policy/policy_config.hpp"

#include <string>

#include "internal/com_runtime.hpp"
#include "internal/rt_assert.hpp"
#include "policy/audio_policy_config.hpp"

namespace sr::audio::policy {

namespace {

std::wstring QueryCurrentDefaultId(IMMDeviceEnumerator* enumerator, EDataFlow eflow, ERole role) noexcept {
    if (!enumerator) {
        return {};
    }
    detail::ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eflow, role, dev.Put())) || !dev) {
        return {};
    }
    detail::CoTaskMemWideGuard id_guard;
    if (FAILED(dev->GetId(id_guard.Put())) || id_guard.Empty()) {
        return {};
    }
    return std::wstring(id_guard.Get());
}

} // namespace

HRESULT PolicyConfig::EnsureInitialized() noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (policy_) {
        return S_OK;
    }

    const HRESULT hr = CoCreateInstance(
        kClsidPolicyConfigClient,
        nullptr,
        CLSCTX_ALL,
        kIidPolicyConfig,
        policy_.PutVoid());

    if (FAILED(hr)) {
        policy_.Reset();
    }
    return hr;
}

void PolicyConfig::Reset() noexcept {
    policy_.Reset();
}

HRESULT PolicyConfig::SetDefaultDeviceAtomic(
    IMMDeviceEnumerator* enumerator,
    std::wstring_view    device_id,
    DataFlow             flow,
    bool                 include_comms) noexcept
{
    SR_ASSERT_NOT_RT_THREAD();
    const std::wstring short_id = UnpackDeviceId(device_id);
    if (short_id.empty()) {
        return E_INVALIDARG;
    }

    HRESULT hr = EnsureInitialized();
    if (FAILED(hr)) {
        return hr;
    }

    const EDataFlow eflow = (flow == DataFlow::Capture) ? eCapture : eRender;

    // Capture current defaults for atomic rollback (skip eMultimedia query when include_comms == false)
    const std::wstring prev_console    = QueryCurrentDefaultId(enumerator, eflow, eConsole);
    const std::wstring prev_multimedia = include_comms
        ? QueryCurrentDefaultId(enumerator, eflow, eMultimedia)
        : std::wstring{};

    // Step 1: eConsole (retry once on stale proxy fault before any state has been mutated)
    hr = policy_->SetDefaultEndpoint(short_id.c_str(), eConsole);
    if (FAILED(hr) && detail::IsAudioServiceFault(hr)) {
        Reset();
        if (SUCCEEDED(EnsureInitialized())) {
            hr = policy_->SetDefaultEndpoint(short_id.c_str(), eConsole);
        }
    }
    if (FAILED(hr)) {
        if (detail::IsAudioServiceFault(hr)) {
            Reset();
        }
        return hr;
    }

    // Step 2: eMultimedia (rollback eConsole on failure)
    hr = policy_->SetDefaultEndpoint(short_id.c_str(), eMultimedia);
    if (FAILED(hr)) {
        if (detail::IsAudioServiceFault(hr)) {
            Reset();
        } else if (!prev_console.empty()) {
            (void)policy_->SetDefaultEndpoint(prev_console.c_str(), eConsole);
        }
        return hr;
    }

    // Step 3 (optional): eCommunications (rollback eMultimedia and eConsole on failure)
    if (include_comms) {
        hr = policy_->SetDefaultEndpoint(short_id.c_str(), eCommunications);
        if (FAILED(hr)) {
            if (detail::IsAudioServiceFault(hr)) {
                Reset();
            } else {
                if (!prev_multimedia.empty()) {
                    (void)policy_->SetDefaultEndpoint(prev_multimedia.c_str(), eMultimedia);
                }
                if (!prev_console.empty()) {
                    (void)policy_->SetDefaultEndpoint(prev_console.c_str(), eConsole);
                }
            }
            return hr;
        }
    }

    return S_OK;
}

} // namespace sr::audio::policy
