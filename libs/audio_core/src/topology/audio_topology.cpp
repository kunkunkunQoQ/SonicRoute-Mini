#include "topology/audio_topology.hpp"

#include <algorithm>
#include <cmath>
#include <new>

#include <audioclient.h>
#include <mmreg.h>
#include <propidl.h>

#include "internal/com_runtime.hpp"
#include "internal/rt_assert.hpp"

namespace sr::audio::topology {

namespace {

// CLSID_MMDeviceEnumerator = {BCDE0395-E52F-467C-8E3D-C4579291692E}
inline constexpr GUID kClsidMmDeviceEnumerator = {
    0xbcde0395u, 0xe52fu, 0x467cu,
    { 0x8eu, 0x3du, 0xc4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2eu }
};

// Filtered property keys (exact Windows SDK values; avoids uuid.lib / INITGUID linkage issues)
inline constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    { 0xa45c254eu, 0xdf1cu, 0x4efdu, { 0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u } },
    14u
};

inline constexpr PROPERTYKEY kPkeyAudioEngineDeviceFormat = {
    { 0xf19f064du, 0x082cu, 0x4e27u, { 0xbcu, 0x73u, 0x68u, 0x82u, 0xa1u, 0xbbu, 0x8eu, 0x4cu } },
    0u
};

inline constexpr PROPERTYKEY kPkeyAudioEngineOemFormat = {
    { 0xe4870e26u, 0x3cc5u, 0x4cd2u, { 0xbau, 0x46u, 0xcau, 0x0au, 0x9au, 0x70u, 0xedu, 0x04u } },
    3u
};

inline constexpr PROPERTYKEY kPkeyAudioEndpointDisableSysFx = {
    { 0x1da5d803u, 0xd492u, 0x4eddu, { 0x8cu, 0x23u, 0xe0u, 0xc0u, 0xffu, 0xeeu, 0x7fu, 0x0eu } },
    5u
};

bool PropertyKeyEquals(const PROPERTYKEY& a, const PROPERTYKEY& b) noexcept {
    return a.pid == b.pid && IsEqualGUID(a.fmtid, b.fmtid) != FALSE;
}

bool IsTrackedDeviceProperty(const PROPERTYKEY& key) noexcept {
    return PropertyKeyEquals(key, kPkeyDeviceFriendlyName) ||
           PropertyKeyEquals(key, kPkeyAudioEngineDeviceFormat) ||
           PropertyKeyEquals(key, kPkeyAudioEngineOemFormat) ||
           PropertyKeyEquals(key, kPkeyAudioEndpointDisableSysFx);
}

class PropVariantGuard {
public:
    PropVariantGuard() noexcept { PropVariantInit(&pv_); }
    PropVariantGuard(const PropVariantGuard&) = delete;
    PropVariantGuard& operator=(const PropVariantGuard&) = delete;
    ~PropVariantGuard() noexcept { (void)PropVariantClear(&pv_); }

    PROPVARIANT* Put() noexcept {
        (void)PropVariantClear(&pv_);
        return &pv_;
    }
    const PROPVARIANT& Get() const noexcept { return pv_; }

private:
    PROPVARIANT pv_{};
};

// Non-reentrant IMMNotificationClient: ONLY sets atomic dirty bits + SetEvent!
class DeviceNotificationCallback final
    : public detail::ComObjectBase<DeviceNotificationCallback, IMMNotificationClient>
{
public:
    explicit DeviceNotificationCallback(TopologySignalHub* hub) noexcept : hub_(hub) {
        if (hub_) {
            hub_->AddRef();
        }
    }

    ~DeviceNotificationCallback() noexcept override {
        if (hub_) {
            hub_->Release();
            hub_ = nullptr;
        }
    }

    STDMETHODIMP OnDeviceStateChanged(LPCWSTR id, DWORD dwNewState) noexcept override {
        if (hub_) {
            uint32_t bits = DirtyBits::Devices;
            if (dwNewState == DEVICE_STATE_ACTIVE) {
                bits |= DirtyBits::DeviceActivated;
            } else {
                hub_->transitions.Removed(id);
            }
            hub_->Signal(bits);
        }
        return S_OK;
    }

    STDMETHODIMP OnDeviceAdded(LPCWSTR /*pwstrDeviceId*/) noexcept override {
        if (hub_) {
            hub_->Signal(DirtyBits::Devices);
        }
        return S_OK;
    }

    STDMETHODIMP OnDeviceRemoved(LPCWSTR id) noexcept override {
        if (hub_) {
            hub_->transitions.Removed(id);
            hub_->Signal(DirtyBits::Devices);
        }
        return S_OK;
    }

    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow /*flow*/, ERole /*role*/, LPCWSTR /*pwstrDefaultDeviceId*/) noexcept override {
        if (hub_) {
            hub_->Signal(DirtyBits::DefaultDevice | DirtyBits::Devices);
        }
        return S_OK;
    }

    STDMETHODIMP OnPropertyValueChanged(LPCWSTR /*pwstrDeviceId*/, const PROPERTYKEY key) noexcept override {
        if (hub_ && IsTrackedDeviceProperty(key)) {
            hub_->Signal(DirtyBits::Devices);
        }
        return S_OK;
    }

private:
    TopologySignalHub* hub_ = nullptr;
};

// Non-reentrant IAudioEndpointVolumeCallback with echo-loop GUID filtering
class EndpointVolumeCallback final
    : public detail::ComObjectBase<EndpointVolumeCallback, IAudioEndpointVolumeCallback>
{
public:
    explicit EndpointVolumeCallback(TopologySignalHub* hub) noexcept : hub_(hub) {
        if (hub_) {
            hub_->AddRef();
        }
    }

    ~EndpointVolumeCallback() noexcept override {
        if (hub_) {
            hub_->Release();
            hub_ = nullptr;
        }
    }

    STDMETHODIMP OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA pNotify) noexcept override {
        if (pNotify && IsEqualGUID(pNotify->guidEventContext, detail::kSonicRouteEventContextGuid)) {
            return S_OK; // Break echo loop from our own writes
        }
        if (hub_) {
            hub_->Signal(DirtyBits::Volumes);
        }
        return S_OK;
    }

private:
    TopologySignalHub* hub_ = nullptr;
};

// Non-reentrant IAudioSessionNotification: signals worker to refresh & re-apply route memory
class SessionNotificationCallback final
    : public detail::ComObjectBase<SessionNotificationCallback, IAudioSessionNotification>
{
public:
    explicit SessionNotificationCallback(TopologySignalHub* hub) noexcept : hub_(hub) {
        if (hub_) {
            hub_->AddRef();
        }
    }

    ~SessionNotificationCallback() noexcept override {
        if (hub_) {
            hub_->Release();
            hub_ = nullptr;
        }
    }

    STDMETHODIMP OnSessionCreated(IAudioSessionControl* /*NewSession*/) noexcept override {
        if (hub_) {
            hub_->Signal(DirtyBits::Sessions);
        }
        return S_OK;
    }

private:
    TopologySignalHub* hub_ = nullptr;
};

// Non-reentrant IAudioSessionEvents: tracks volume/mute/state transitions with echo-loop check
class SessionEventsCallback final
    : public detail::ComObjectBase<SessionEventsCallback, IAudioSessionEvents>
{
public:
    explicit SessionEventsCallback(TopologySignalHub* hub) noexcept : hub_(hub) {
        if (hub_) {
            hub_->AddRef();
        }
    }

    ~SessionEventsCallback() noexcept override {
        if (hub_) {
            hub_->Release();
            hub_ = nullptr;
        }
    }

    STDMETHODIMP OnDisplayNameChanged(LPCWSTR /*NewDisplayName*/, LPCGUID /*EventContext*/) noexcept override {
        if (hub_) {
            hub_->Signal(DirtyBits::Sessions);
        }
        return S_OK;
    }

    STDMETHODIMP OnIconPathChanged(LPCWSTR /*NewIconPath*/, LPCGUID /*EventContext*/) noexcept override {
        if (hub_) {
            hub_->Signal(DirtyBits::Sessions);
        }
        return S_OK;
    }

    STDMETHODIMP OnSimpleVolumeChanged(float /*NewVolume*/, BOOL /*NewMute*/, LPCGUID EventContext) noexcept override {
        if (EventContext && IsEqualGUID(*EventContext, detail::kSonicRouteEventContextGuid)) {
            return S_OK; // Break echo loop
        }
        if (hub_) {
            hub_->Signal(DirtyBits::Volumes);
        }
        return S_OK;
    }

    STDMETHODIMP OnChannelVolumeChanged(DWORD /*ChannelCount*/, float /*NewChannelVolumeArray*/[], DWORD /*ChangedChannel*/, LPCGUID /*EventContext*/) noexcept override {
        return S_OK;
    }

    STDMETHODIMP OnGroupingParamChanged(LPCGUID /*NewGroupingParam*/, LPCGUID /*EventContext*/) noexcept override {
        return S_OK;
    }

    STDMETHODIMP OnStateChanged(AudioSessionState /*NewState*/) noexcept override {
        if (hub_) {
            hub_->Signal(DirtyBits::Sessions);
        }
        return S_OK;
    }

    STDMETHODIMP OnSessionDisconnected(AudioSessionDisconnectReason DisconnectReason) noexcept override {
        if (hub_) {
            uint32_t bits = DirtyBits::Sessions;
            if (DisconnectReason == DisconnectReasonServerShutdown) {
                bits |= DirtyBits::NeedsRecovery;
            }
            hub_->Signal(bits);
        }
        return S_OK;
    }

private:
    TopologySignalHub* hub_ = nullptr;
};

std::wstring QueryDefaultEndpointId(IMMDeviceEnumerator* enumerator, EDataFlow eflow, ERole role) noexcept {
    if (!enumerator) {
        return {};
    }
    detail::ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eflow, role, dev.Put())) || !dev) {
        return {};
    }
    detail::CoTaskMemWideGuard id;
    if (FAILED(dev->GetId(id.Put())) || id.Empty()) {
        return {};
    }
    return std::wstring(id.Get());
}

void ExtractWaveFormat(IPropertyStore* store, uint32_t& out_rate, uint16_t& out_channels, uint16_t& out_bits) noexcept {
    out_rate     = 0u;
    out_channels = 0u;
    out_bits     = 0u;
    if (!store) {
        return;
    }

    auto read_key = [&](const PROPERTYKEY& pkey) noexcept -> bool {
        PropVariantGuard pv;
        if (FAILED(store->GetValue(pkey, pv.Put()))) {
            return false;
        }
        const PROPVARIANT& v = pv.Get();
        if (v.vt != VT_BLOB || !v.blob.pBlobData || v.blob.cbSize < sizeof(WAVEFORMATEX)) {
            return false;
        }
        const auto* wfx = reinterpret_cast<const WAVEFORMATEX*>(v.blob.pBlobData);
        if (wfx->nSamplesPerSec == 0u || wfx->nChannels == 0u) {
            return false;
        }
        out_rate     = static_cast<uint32_t>(wfx->nSamplesPerSec);
        out_channels = static_cast<uint16_t>(wfx->nChannels);
        out_bits     = static_cast<uint16_t>(wfx->wBitsPerSample);

        if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && v.blob.cbSize >= sizeof(WAVEFORMATEXTENSIBLE)) {
            const auto* wfex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(v.blob.pBlobData);
            if (wfex->Samples.wValidBitsPerSample > 0u) {
                out_bits = static_cast<uint16_t>(wfex->Samples.wValidBitsPerSample);
            }
        }
        return true;
    };

    if (!read_key(kPkeyAudioEngineDeviceFormat)) {
        (void)read_key(kPkeyAudioEngineOemFormat);
    }
}

float ClampScalar(float v) noexcept {
    if (!std::isfinite(v)) {
        return 0.0f;
    }
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

bool ComputeTargetMute(MuteOp op, bool current_muted) noexcept {
    switch (op) {
        case MuteOp::Unmute: return false;
        case MuteOp::Mute:   return true;
        case MuteOp::Toggle: return !current_muted;
        case MuteOp::Unchanged:
        default:             return current_muted;
    }
}

} // namespace

AudioTopology::~AudioTopology() noexcept {
    Shutdown();
}

HRESULT AudioTopology::Initialize(HANDLE engine_wake_event, bool include_system_sounds) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    Shutdown();

    include_system_sounds_ = include_system_sounds;

    HANDLE dup_wake = nullptr;
    if (engine_wake_event) {
        if (!DuplicateHandle(
                GetCurrentProcess(),
                engine_wake_event,
                GetCurrentProcess(),
                &dup_wake,
                0,
                FALSE,
                DUPLICATE_SAME_ACCESS))
        {
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }

    signal_hub_ = new (std::nothrow) TopologySignalHub();
    if (!signal_hub_) {
        if (dup_wake) {
            CloseHandle(dup_wake);
        }
        return E_OUTOFMEMORY;
    }
    signal_hub_->wake_event = dup_wake;

    return Recover();
}

void AudioTopology::Shutdown() noexcept {
    UnregisterAllWatches();

    if (device_notify_reg_ && enumerator_ && device_notify_cb_) {
        (void)enumerator_->UnregisterEndpointNotificationCallback(device_notify_cb_.Get());
    }
    device_notify_reg_ = false;
    device_notify_cb_.Reset();
    enumerator_.Reset();

    meter_slots_.clear();
    active_meterable_count_ = 0u;

    if (signal_hub_) {
        signal_hub_->alive.store(false, std::memory_order_release);
        signal_hub_->Release();
        signal_hub_ = nullptr;
    }
}

HRESULT AudioTopology::Recover() noexcept {
    SR_ASSERT_NOT_RT_THREAD();

    UnregisterAllWatches();

    if (device_notify_reg_ && enumerator_ && device_notify_cb_) {
        (void)enumerator_->UnregisterEndpointNotificationCallback(device_notify_cb_.Get());
    }
    device_notify_reg_ = false;
    device_notify_cb_.Reset();
    enumerator_.Reset();
    meter_slots_.clear();
    active_meterable_count_ = 0u;

    const HRESULT hr = CoCreateInstance(
        kClsidMmDeviceEnumerator,
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        enumerator_.PutVoid());

    if (FAILED(hr) || !enumerator_) {
        enumerator_.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    }

    if (signal_hub_) {
        auto cb = detail::MakeComObject<DeviceNotificationCallback>(signal_hub_);
        if (!cb) {
            enumerator_.Reset();
            return E_OUTOFMEMORY;
        }
        const HRESULT registration = enumerator_->RegisterEndpointNotificationCallback(cb.Get());
        if (FAILED(registration)) {
            enumerator_.Reset();
            return registration;
        }
        device_notify_cb_ = cb;
        device_notify_reg_ = true;
    }

    return S_OK;
}

void AudioTopology::SetWatchMode(WatchMode mode) noexcept {
    watch_mode_ = mode;
    if (mode == WatchMode::None) {
        // Immediately detach all per-endpoint & per-session watches to guarantee zero idle wakeups
        for (auto& ep : endpoint_controls_) {
            if (ep.vol_cb_registered && ep.volume && ep.vol_cb) {
                (void)ep.volume->UnregisterControlChangeNotify(ep.vol_cb.Get());
            }
            ep.vol_cb_registered = false;
            ep.vol_cb.Reset();

            if (ep.session_cb_registered && ep.session_mgr && ep.session_cb) {
                (void)ep.session_mgr->UnregisterSessionNotification(ep.session_cb.Get());
            }
            ep.session_cb_registered = false;
            ep.session_cb.Reset();
        }
        UnregisterSessionEventWatches(false);
    } else if (mode == WatchMode::SessionCreation) {
        // Detach volume & non-mirror session-event watches while keeping session-creation
        // notifications and mirror-source session watches alive (zero rebuild on downgrade!).
        for (auto& ep : endpoint_controls_) {
            if (ep.vol_cb_registered && ep.volume && ep.vol_cb) {
                (void)ep.volume->UnregisterControlChangeNotify(ep.vol_cb.Get());
            }
            ep.vol_cb_registered = false;
            ep.vol_cb.Reset();
        }
        UnregisterSessionEventWatches(true);
    }
}

void AudioTopology::SetMeteringEnabled(bool enabled) noexcept {
    metering_enabled_ = enabled;
    if (!enabled) {
        meter_slots_.clear();
        endpoint_meter_count_ = 0u;
    }
}

uint32_t AudioTopology::ConsumeDirtyFlags() noexcept {
    if (!signal_hub_) {
        return DirtyBits::None;
    }
    return signal_hub_->dirty_flags.exchange(DirtyBits::None, std::memory_order_acq_rel);
}

void AudioTopology::UnregisterSessionEventWatches(bool keep_mirror_sources) noexcept {
    for (auto& s : session_controls_) {
        if (keep_mirror_sources && s.flow == DataFlow::Render && !s.is_system_sounds &&
            std::find(mirror_sources_.begin(), mirror_sources_.end(), s.pid) != mirror_sources_.end()) {
            continue;
        }
        if (s.events_registered && s.session_ctrl && s.events_cb) {
            (void)s.session_ctrl->UnregisterAudioSessionNotification(s.events_cb.Get());
        }
        s.events_registered = false;
        s.events_cb.Reset();
    }
}

bool AudioTopology::ResolveIndirectCached(std::wstring_view raw, std::wstring& out_resolved) noexcept {
    out_resolved.clear();
    if (raw.empty()) {
        return false;
    }
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : raw) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    for (size_t i = 0; i < indirect_str_cache_.size(); ++i) {
        if (indirect_str_cache_[i].hash == h && indirect_str_cache_[i].raw == raw) {
            if (i + 1u < indirect_str_cache_.size()) {
                IndirectStrCacheEntry hit = std::move(indirect_str_cache_[i]);
                indirect_str_cache_.erase(indirect_str_cache_.begin() + static_cast<ptrdiff_t>(i));
                indirect_str_cache_.push_back(std::move(hit));
            }
            const auto& mru = indirect_str_cache_.back();
            if (mru.ok) {
                out_resolved = mru.resolved;
                return true;
            }
            return false;
        }
    }

    const bool ok = detail::ResolveIndirectString(raw, out_resolved);
    constexpr size_t kMaxIndirectCache = 64u;
    if (indirect_str_cache_.size() >= kMaxIndirectCache) {
        indirect_str_cache_.erase(indirect_str_cache_.begin());
    }
    indirect_str_cache_.push_back(IndirectStrCacheEntry{ h, std::wstring(raw), ok ? out_resolved : std::wstring{}, ok });
    return ok;
}

void AudioTopology::UnregisterAllWatches() noexcept {
    UnregisterSessionEventWatches(false);
    session_controls_.clear();

    for (auto& ep : endpoint_controls_) {
        if (ep.vol_cb_registered && ep.volume && ep.vol_cb) {
            (void)ep.volume->UnregisterControlChangeNotify(ep.vol_cb.Get());
        }
        if (ep.session_cb_registered && ep.session_mgr && ep.session_cb) {
            (void)ep.session_mgr->UnregisterSessionNotification(ep.session_cb.Get());
        }
    }
    endpoint_controls_.clear();
}

HRESULT AudioTopology::EnumerateFlowEndpoints(
    DataFlow                   flow,
    std::vector<EndpointInfo>& out_endpoints,
    std::wstring&              out_default_id,
    uint32_t&                  next_peak_slot) noexcept
{
    out_endpoints.clear();
    out_default_id.clear();
    if (!enumerator_) {
        return E_POINTER;
    }

    const EDataFlow eflow = (flow == DataFlow::Capture) ? eCapture : eRender;
    const std::wstring def_console    = QueryDefaultEndpointId(enumerator_.Get(), eflow, eConsole);
    const std::wstring def_multimedia = QueryDefaultEndpointId(enumerator_.Get(), eflow, eMultimedia);
    const std::wstring def_comms      = QueryDefaultEndpointId(enumerator_.Get(), eflow, eCommunications);
    out_default_id = !def_multimedia.empty() ? def_multimedia : def_console;

    detail::ComPtr<IMMDeviceCollection> collection;
    HRESULT hr = enumerator_->EnumAudioEndpoints(eflow, DEVICE_STATE_ACTIVE, collection.Put());
    if (FAILED(hr) || !collection) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    UINT count = 0u;
    hr = collection->GetCount(&count);
    if (FAILED(hr)) {
        return hr;
    }

    out_endpoints.reserve(count);

    for (UINT i = 0u; i < count; ++i) {
        detail::ComPtr<IMMDevice> device;
        if (FAILED(collection->Item(i, device.Put())) || !device) {
            continue;
        }

        detail::CoTaskMemWideGuard raw_id;
        if (FAILED(device->GetId(raw_id.Put())) || raw_id.Empty()) {
            continue;
        }

        EndpointInfo info{};
        info.id                    = raw_id.Get();
        info.endpoint_hash         = HashWideInsensitive(info.id.c_str());
        info.flow                  = flow;
        info.available             = true;
        info.is_default_console    = !def_console.empty() && detail::WideEqualsInsensitive(info.id, def_console);
        info.is_default_multimedia = !def_multimedia.empty() && detail::WideEqualsInsensitive(info.id, def_multimedia);
        info.is_default_comms      = !def_comms.empty() && detail::WideEqualsInsensitive(info.id, def_comms);

        detail::ComPtr<IPropertyStore> store;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, store.Put())) && store) {
            PropVariantGuard pv_name;
            if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, pv_name.Put())) &&
                pv_name.Get().vt == VT_LPWSTR && pv_name.Get().pwszVal)
            {
                info.friendly_name.assign(pv_name.Get().pwszVal);
            }
            ExtractWaveFormat(store.Get(), info.sample_rate_hz, info.channels, info.bits_per_sample);
        }
        if (info.friendly_name.empty()) {
            info.friendly_name = info.id;
        }

        EndpointControlEntry ctrl{};
        ctrl.endpoint_hash = info.endpoint_hash;
        ctrl.flow          = flow;
        ctrl.id            = info.id;

        const HRESULT hr_vol = device->Activate(
            __uuidof(IAudioEndpointVolume),
            CLSCTX_ALL,
            nullptr,
            ctrl.volume.PutVoid());

        if (SUCCEEDED(hr_vol) && ctrl.volume) {
            float scalar = 1.0f;
            if (SUCCEEDED(ctrl.volume->GetMasterVolumeLevelScalar(&scalar))) {
                info.volume_scalar = ClampScalar(scalar);
            }
            BOOL muted = FALSE;
            if (SUCCEEDED(ctrl.volume->GetMute(&muted))) {
                info.muted = (muted != FALSE);
            }

            if (watch_mode_ == WatchMode::Full && signal_hub_) {
                auto cb = detail::MakeComObject<EndpointVolumeCallback>(signal_hub_);
                if (cb && SUCCEEDED(ctrl.volume->RegisterControlChangeNotify(cb.Get()))) {
                    ctrl.vol_cb            = cb;
                    ctrl.vol_cb_registered = true;
                }
            }
        } else if (hr_vol == AUDCLNT_E_DEVICE_IN_USE) {
            info.diagnostics |= DiagnosticFlags::DeviceInExclusiveUse;
        }

        // Activate IAudioSessionManager2 for session enumeration & optional OnSessionCreated watch.
        // Note: EnumerateFlowSessions runs immediately after EnumerateFlowEndpoints in RebuildSnapshot
        // and calls GetSessionEnumerator() + GetCount() on every endpoint, arming OnSessionCreated
        // without needing a duplicate arm_enum pass here.
        if (SUCCEEDED(device->Activate(
                __uuidof(IAudioSessionManager2),
                CLSCTX_ALL,
                nullptr,
                ctrl.session_mgr.PutVoid())) && ctrl.session_mgr)
        {
            if (watch_mode_ != WatchMode::None && signal_hub_) {
                auto scb = detail::MakeComObject<SessionNotificationCallback>(signal_hub_);
                if (scb && SUCCEEDED(ctrl.session_mgr->RegisterSessionNotification(scb.Get()))) {
                    ctrl.session_cb            = scb;
                    ctrl.session_cb_registered = true;
                }
            }
        }

        // Assign endpoint peak slot; activate IAudioMeterInformation lazily ONLY when metering is active
        if (next_peak_slot < kMaxPeakSlots) {
            info.peak_slot = next_peak_slot++;
            if (metering_enabled_) {
                detail::ComPtr<IAudioMeterInformation> meter;
                if (SUCCEEDED(device->Activate(
                        __uuidof(IAudioMeterInformation),
                        CLSCTX_ALL,
                        nullptr,
                        meter.PutVoid())) && meter)
                {
                    MeterSlotBinding binding{};
                    binding.slot = info.peak_slot;
                    binding.meters.push_back(std::move(meter));
                    meter_slots_.push_back(std::move(binding));
                }
            }
        }

        endpoint_controls_.push_back(std::move(ctrl));
        out_endpoints.push_back(std::move(info));
    }

    return S_OK;
}

HRESULT AudioTopology::EnumerateFlowSessions(
    DataFlow                                                          flow,
    std::vector<AppAudioInfo>&                                        apps,
    std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>>& app_meters,
    std::vector<PassPidCacheEntry>&                                   pass_pid_cache) noexcept
{
    for (auto& ep_ctrl : endpoint_controls_) {
        if (ep_ctrl.flow != flow || !ep_ctrl.session_mgr) {
            continue;
        }

        detail::ComPtr<IAudioSessionEnumerator> session_enum;
        const HRESULT hr = ep_ctrl.session_mgr->GetSessionEnumerator(session_enum.Put());
        if (FAILED(hr) || !session_enum) {
            if (detail::IsAudioServiceFault(hr)) {
                return hr;
            }
            continue;
        }

        int session_count = 0;
        if (FAILED(session_enum->GetCount(&session_count)) || session_count <= 0) {
            continue;
        }

        for (int i = 0; i < session_count; ++i) {
            detail::ComPtr<IAudioSessionControl> base_ctrl;
            if (FAILED(session_enum->GetSession(i, base_ctrl.Put())) || !base_ctrl) {
                continue;
            }

            AudioSessionState state = AudioSessionStateInactive;
            if (FAILED(base_ctrl->GetState(&state)) || state == AudioSessionStateExpired) {
                continue;
            }

            detail::ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(base_ctrl.As(ctrl2)) || !ctrl2) {
                continue;
            }

            DWORD raw_pid = 0u;
            (void)ctrl2->GetProcessId(&raw_pid);
            const bool is_sys = (raw_pid == 0u) || (ctrl2->IsSystemSoundsSession() == S_OK);
            if (is_sys && !include_system_sounds_) {
                continue;
            }

            const bool is_active = (state == AudioSessionStateActive);

            // Read session display name & icon path (never load shlwapi for built-in System Sounds)
            std::wstring session_display_name;
            std::wstring session_icon_path;
            std::wstring session_identifier;

            if (!is_sys) {
                detail::CoTaskMemWideGuard disp;
                if (SUCCEEDED(base_ctrl->GetDisplayName(disp.Put())) && !disp.Empty()) {
                    const std::wstring_view raw_disp(disp.Get());
                    if (raw_disp[0] == L'@') {
                        std::wstring resolved;
                        if (ResolveIndirectCached(raw_disp, resolved)) {
                            session_display_name = std::move(resolved);
                        }
                    } else {
                        session_display_name.assign(raw_disp);
                    }
                }

                detail::CoTaskMemWideGuard icon;
                if (SUCCEEDED(base_ctrl->GetIconPath(icon.Put())) && !icon.Empty()) {
                    session_icon_path.assign(icon.Get());
                }

                detail::CoTaskMemWideGuard sid;
                if (SUCCEEDED(ctrl2->GetSessionIdentifier(sid.Put())) && !sid.Empty()) {
                    session_identifier.assign(sid.Get());
                }
            }

            ProcessInfo proc{};
            if (!is_sys) {
                const uint32_t rpid = static_cast<uint32_t>(raw_pid);
                ProcessResolveStatus status = ProcessResolveStatus::DeadOrInvalid;
                bool found_in_pass = false;
                for (const auto& cached : pass_pid_cache) {
                    if (cached.raw_pid == rpid) {
                        status = cached.status;
                        if (status == ProcessResolveStatus::Alive) {
                            proc = cached.info;
                        }
                        found_in_pass = true;
                        break;
                    }
                }
                if (!found_in_pass) {
                    status = process_resolver_.Resolve(rpid, proc);
                    pass_pid_cache.push_back(PassPidCacheEntry{ rpid, status, proc });
                }
                if (status != ProcessResolveStatus::Alive) {
                    continue;
                }
                if (flow == DataFlow::Render &&
                    ProcessIdentityResolver::IsSvchostBluetoothMonitor(proc.process_name, session_identifier, session_display_name))
                {
                    continue;
                }
            }

            const uint32_t effective_pid = is_sys ? 0u : proc.pid;

            // Extract simple volume + lazy active-only meter
            detail::ComPtr<ISimpleAudioVolume> simple_vol;
            float session_vol  = 1.0f;
            bool  session_mute = false;
            if (SUCCEEDED(base_ctrl.As(simple_vol)) && simple_vol) {
                float v = 1.0f;
                if (SUCCEEDED(simple_vol->GetMasterVolume(&v))) {
                    session_vol = ClampScalar(v);
                }
                BOOL m = FALSE;
                if (SUCCEEDED(simple_vol->GetMute(&m))) {
                    session_mute = (m != FALSE);
                }
            }

            // Only bind IAudioMeterInformation for ACTIVE sessions while metering is enabled:
            // OnStateChanged fires immediately if an inactive session activates later.
            detail::ComPtr<IAudioMeterInformation> session_meter;
            if (metering_enabled_ && is_active) {
                (void)base_ctrl.As(session_meter);
            }

            // Track session control for fast SetAppVolume & optional IAudioSessionEvents
            SessionControlBinding scb{};
            scb.pid              = effective_pid;
            scb.flow             = flow;
            scb.is_system_sounds = is_sys;
            scb.is_active        = is_active;
            scb.simple_volume    = simple_vol;
            scb.session_ctrl     = base_ctrl;
            const bool mirror_source = flow == DataFlow::Render &&
                std::find(mirror_sources_.begin(), mirror_sources_.end(), effective_pid) != mirror_sources_.end();
            if ((watch_mode_ == WatchMode::Full || mirror_source) && signal_hub_) {
                auto ev = detail::MakeComObject<SessionEventsCallback>(signal_hub_);
                if (ev && SUCCEEDED(base_ctrl->RegisterAudioSessionNotification(ev.Get()))) {
                    scb.events_cb         = ev;
                    scb.events_registered = true;
                }
            }
            session_controls_.push_back(std::move(scb));

            // Find or create merged AppAudioInfo entry per PID (or System Sounds)
            size_t app_idx = apps.size();
            for (size_t k = 0; k < apps.size(); ++k) {
                if (is_sys) {
                    if (apps[k].is_system_sounds) {
                        app_idx = k;
                        break;
                    }
                } else if (!apps[k].is_system_sounds && apps[k].pid == effective_pid) {
                    app_idx = k;
                    break;
                }
            }

            if (app_idx == apps.size()) {
                AppAudioInfo entry{};
                if (is_sys) {
                    entry.pid              = 0u;
                    entry.is_system_sounds = true;
                    entry.app_identity_key = L"sys:sounds";
                    entry.identity_hash    = HashWideInsensitive(entry.app_identity_key.c_str());
                    entry.process_name     = L"System Sounds";
                    entry.display_name     = L"System Sounds";
                } else {
                    entry.pid               = proc.pid;
                    entry.process_create_ft = proc.process_create_ft;
                    entry.identity_hash     = proc.identity_hash;
                    entry.app_identity_key  = proc.app_identity_key;
                    entry.process_name      = proc.process_name;
                    if (proc.protected_fallback) {
                        entry.diagnostics |= DiagnosticFlags::ProtectedProcessFallback;
                        entry.display_name = !session_display_name.empty() ? session_display_name : proc.display_name;
                    } else {
                        entry.display_name = !proc.display_name.empty()
                                                 ? proc.display_name
                                                 : (!session_display_name.empty() ? session_display_name : proc.process_name);
                    }
                    entry.icon_path = !session_icon_path.empty() ? session_icon_path : proc.exe_path;
                }
                apps.push_back(std::move(entry));
                app_meters.emplace_back();
            }

            AppAudioInfo& app = apps[app_idx];
            app.session_count += 1u;

            if (!is_sys && app.icon_path.empty() && !session_icon_path.empty()) {
                app.icon_path = session_icon_path;
            }
            if (!is_sys && HasFlag(app.diagnostics, DiagnosticFlags::ProtectedProcessFallback) &&
                !session_display_name.empty() && app.display_name == L"Protected Process")
            {
                app.display_name = session_display_name;
            }

            if (flow == DataFlow::Render) {
                const bool take_vol = !app.has_render_session || (is_active && !app.has_active_render);
                app.has_render_session = true;
                if (is_active) {
                    app.has_active_render = true;
                    if (mirror_source && (app.active_render_ids.empty() || app.active_render_ids.back() != ep_ctrl.id)) {
                        app.active_render_ids.push_back(ep_ctrl.id);
                    }
                }
                if (take_vol) {
                    app.render_volume = session_vol;
                    app.render_muted  = session_mute;
                }
            } else {
                const bool take_vol = !app.has_capture_session || (is_active && !app.has_active_capture);
                app.has_capture_session = true;
                if (is_active) {
                    app.has_active_capture = true;
                }
                if (take_vol) {
                    app.capture_volume = session_vol;
                    app.capture_muted  = session_mute;
                }
            }

            if (session_meter) {
                app_meters[app_idx].push_back(std::move(session_meter));
            }
        }
    }

    return S_OK;
}

void EndpointTransitions::Removed(const wchar_t* id) noexcept {
    if (id && *id) {
        const auto hash = HashWideInsensitive(id);
        for (auto& slot : removed_) {
            uint64_t empty = 0;
            if (slot.compare_exchange_strong(empty, hash) || empty == hash) return;
        }
    }
    overflow_.store(true);
}

EndpointChanges EndpointTransitions::Collect(const AudioSnapshot& previous, const AudioSnapshot& current) noexcept {
    EndpointChanges changes;
    uint64_t removed[kMaxRemoved]{};
    size_t count = 0;
    for (auto& slot : removed_) {
        if (slot.load() != 0u) removed[count++] = slot.exchange(0u);
    }
    const bool overflow = overflow_.exchange(false);
    const auto compare = [&](const auto& before, const auto& after) {
        const auto find = [](const auto& endpoints, const EndpointInfo& ep) {
            return std::find_if(endpoints.begin(), endpoints.end(), [&](const EndpointInfo& e) {
                return e.endpoint_hash == ep.endpoint_hash && detail::WideEqualsInsensitive(e.id, ep.id);
            });
        };
        for (const auto& prev : before) {
            if (find(after, prev) == after.end()) changes.invalidated.push_back(prev.id);
        }
        for (const auto& ep : after) {
            const auto old = find(before, ep);
            const bool arrived = old == before.end() ||
                std::find(removed, removed + count, ep.endpoint_hash) != removed + count;
            if (arrived) changes.arrived.push_back(ep.id);
            if (arrived || overflow || old->sample_rate_hz != ep.sample_rate_hz ||
                old->channels != ep.channels || old->bits_per_sample != ep.bits_per_sample) {
                changes.invalidated.push_back(ep.id);
            }
        }
    };
    compare(previous.render_endpoints, current.render_endpoints);
    compare(previous.capture_endpoints, current.capture_endpoints);
    return changes;
}

void AudioTopology::FinalizeAppsSnapshot(
    AudioSnapshot&                                                    out_snapshot,
    std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>>& app_meters,
    uint32_t&                                                         next_peak_slot,
    policy::AudioPolicyConfig&                                        app_policy) noexcept
{
    // Query persisted routes via AudioPolicyConfig and assign app peak slots
    uint32_t active_count = 0u;
    for (size_t i = 0; i < out_snapshot.apps.size(); ++i) {
        AppAudioInfo& app = out_snapshot.apps[i];

        if (!app.is_system_sounds && app.pid != 0u) {
            if (app.has_render_session) {
                (void)app_policy.GetPersistedEndpoint(app.pid, DataFlow::Render, app.routed_render_id);
            }
            if (app.has_capture_session) {
                (void)app_policy.GetPersistedEndpoint(app.pid, DataFlow::Capture, app.routed_capture_id);
            }
        }

        if (app.has_active_render || app.has_active_capture) {
            active_count += 1u;
        }

        if (next_peak_slot < kMaxPeakSlots) {
            app.peak_slot = next_peak_slot++;
            if (!app_meters[i].empty()) {
                MeterSlotBinding binding{};
                binding.slot   = app.peak_slot;
                binding.meters = std::move(app_meters[i]);
                meter_slots_.push_back(std::move(binding));
            }
        }
    }

    // Group sibling PIDs sharing app_identity_key (excluding System Sounds and PPL fallbacks)
    const size_t n_apps = out_snapshot.apps.size();
    for (size_t i = 0; i < n_apps; ++i) {
        AppAudioInfo& a = out_snapshot.apps[i];
        if (a.is_system_sounds || a.app_identity_key.empty() ||
            HasFlag(a.diagnostics, DiagnosticFlags::ProtectedProcessFallback))
        {
            continue;
        }
        for (size_t j = 0; j < n_apps; ++j) {
            if (i == j) {
                continue;
            }
            const AppAudioInfo& b = out_snapshot.apps[j];
            if (b.is_system_sounds || b.identity_hash != a.identity_hash) {
                continue;
            }
            if (detail::WideEqualsInsensitive(a.app_identity_key, b.app_identity_key)) {
                a.sibling_pids.push_back(b.pid);
            }
        }
    }

    out_snapshot.total_peak_slots = next_peak_slot;
    active_meterable_count_       = active_count;

    // Sort apps matching SonicRoute display order: real apps before system sounds,
    // active render apps first, then locale-insensitive alphabetical by display name.
    std::sort(out_snapshot.apps.begin(), out_snapshot.apps.end(),
        [](const AppAudioInfo& a, const AppAudioInfo& b) noexcept -> bool {
            if (a.is_system_sounds != b.is_system_sounds) {
                return !a.is_system_sounds;
            }
            if (a.has_active_render != b.has_active_render) {
                return a.has_active_render;
            }
            const std::wstring_view na = a.display_name.empty() ? std::wstring_view(a.process_name) : std::wstring_view(a.display_name);
            const std::wstring_view nb = b.display_name.empty() ? std::wstring_view(b.process_name) : std::wstring_view(b.display_name);
            const size_t min_len = std::min(na.size(), nb.size());
            for (size_t i = 0; i < min_len; ++i) {
                wchar_t ca = na[i];
                wchar_t cb = nb[i];
                if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
                if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
                if (ca != cb) return ca < cb;
            }
            if (na.size() != nb.size()) return na.size() < nb.size();
            return a.pid < b.pid;
        });
}

HRESULT AudioTopology::RebuildSnapshot(
    AudioSnapshot&             out_snapshot,
    policy::AudioPolicyConfig& app_policy) noexcept
{
    SR_ASSERT_NOT_RT_THREAD();

    if (!enumerator_) {
        const HRESULT hr_rec = Recover();
        if (FAILED(hr_rec)) {
            return hr_rec;
        }
    }

    UnregisterAllWatches();
    meter_slots_.clear();
    endpoint_meter_count_   = 0u;
    endpoint_peak_slots_    = 0u;
    active_meterable_count_ = 0u;

    uint32_t next_peak_slot = 0u;

    HRESULT hr = EnumerateFlowEndpoints(
        DataFlow::Render,
        out_snapshot.render_endpoints,
        out_snapshot.default_render_id,
        next_peak_slot);
    if (FAILED(hr)) {
        return hr;
    }

    hr = EnumerateFlowEndpoints(
        DataFlow::Capture,
        out_snapshot.capture_endpoints,
        out_snapshot.default_capture_id,
        next_peak_slot);
    if (FAILED(hr)) {
        return hr;
    }

    endpoint_meter_count_ = meter_slots_.size();
    endpoint_peak_slots_  = next_peak_slot;

    // Global mic state
    out_snapshot.any_mic_present = !out_snapshot.capture_endpoints.empty();
    if (out_snapshot.any_mic_present) {
        bool all_muted = true;
        for (const auto& cap : out_snapshot.capture_endpoints) {
            if (!cap.muted) {
                all_muted = false;
                break;
            }
        }
        out_snapshot.all_mics_muted = all_muted;
    } else {
        out_snapshot.all_mics_muted = false;
    }

    // Sessions across render + capture endpoints (deduplicated per PID within this rebuild)
    std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>> app_meters;
    std::vector<PassPidCacheEntry> pass_pid_cache;
    pass_pid_cache.reserve(24u);

    hr = EnumerateFlowSessions(DataFlow::Render, out_snapshot.apps, app_meters, pass_pid_cache);
    if (FAILED(hr)) {
        return hr;
    }
    hr = EnumerateFlowSessions(DataFlow::Capture, out_snapshot.apps, app_meters, pass_pid_cache);
    if (FAILED(hr)) {
        return hr;
    }

    FinalizeAppsSnapshot(out_snapshot, app_meters, next_peak_slot, app_policy);
    return S_OK;
}

HRESULT AudioTopology::RefreshVolumesFast(AudioSnapshot& snap) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    if (!enumerator_ || endpoint_controls_.empty()) {
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }

    auto refresh_endpoints = [&](std::vector<EndpointInfo>& list, DataFlow flow) noexcept -> HRESULT {
        for (auto& ep : list) {
            const EndpointControlEntry* ctrl = nullptr;
            for (const auto& c : endpoint_controls_) {
                if (c.flow == flow && c.endpoint_hash == ep.endpoint_hash &&
                    detail::WideEqualsInsensitive(c.id, ep.id)) {
                    ctrl = &c;
                    break;
                }
            }
            if (!ctrl) {
                return AUDCLNT_E_DEVICE_INVALIDATED;
            }
            if (!ctrl->volume) {
                continue;
            }
            float scalar = ep.volume_scalar;
            HRESULT hr = ctrl->volume->GetMasterVolumeLevelScalar(&scalar);
            if (FAILED(hr)) {
                return hr;
            }
            BOOL muted = ep.muted ? TRUE : FALSE;
            hr = ctrl->volume->GetMute(&muted);
            if (FAILED(hr)) {
                return hr;
            }
            ep.volume_scalar = ClampScalar(scalar);
            ep.muted         = (muted != FALSE);
        }
        return S_OK;
    };

    HRESULT hr = refresh_endpoints(snap.render_endpoints, DataFlow::Render);
    if (FAILED(hr)) return hr;

    hr = refresh_endpoints(snap.capture_endpoints, DataFlow::Capture);
    if (FAILED(hr)) return hr;

    snap.any_mic_present = !snap.capture_endpoints.empty();
    if (snap.any_mic_present) {
        bool all_muted = true;
        for (const auto& cap : snap.capture_endpoints) {
            if (!cap.muted) {
                all_muted = false;
                break;
            }
        }
        snap.all_mics_muted = all_muted;
    } else {
        snap.all_mics_muted = false;
    }

    for (auto& app : snap.apps) {
        auto refresh_flow = [&](DataFlow flow, float& out_vol, bool& out_muted) noexcept -> HRESULT {
            const SessionControlBinding* chosen = nullptr;
            for (const auto& s : session_controls_) {
                if (s.flow != flow || !s.simple_volume) continue;
                const bool match = app.is_system_sounds ? s.is_system_sounds : (!s.is_system_sounds && s.pid == app.pid);
                if (!match) continue;
                if (!chosen || (s.is_active && !chosen->is_active)) {
                    chosen = &s;
                    if (s.is_active) break;
                }
            }
            if (!chosen) return S_OK;
            float v = out_vol;
            HRESULT shr = chosen->simple_volume->GetMasterVolume(&v);
            if (FAILED(shr)) return shr;
            BOOL m = out_muted ? TRUE : FALSE;
            shr = chosen->simple_volume->GetMute(&m);
            if (FAILED(shr)) return shr;
            out_vol   = ClampScalar(v);
            out_muted = (m != FALSE);
            return S_OK;
        };

        if (app.has_render_session) {
            hr = refresh_flow(DataFlow::Render, app.render_volume, app.render_muted);
            if (FAILED(hr)) return hr;
        }
        if (app.has_capture_session) {
            hr = refresh_flow(DataFlow::Capture, app.capture_volume, app.capture_muted);
            if (FAILED(hr)) return hr;
        }
    }

    return S_OK;
}

HRESULT AudioTopology::RebuildSessionsFast(
    const AudioSnapshot&       previous,
    AudioSnapshot&             out_snapshot,
    policy::AudioPolicyConfig& app_policy,
    bool                       refresh_endpoint_volumes) noexcept
{
    SR_ASSERT_NOT_RT_THREAD();
    if (!enumerator_ || endpoint_controls_.empty()) {
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }

    out_snapshot.render_endpoints   = previous.render_endpoints;
    out_snapshot.capture_endpoints  = previous.capture_endpoints;
    out_snapshot.default_render_id  = previous.default_render_id;
    out_snapshot.default_capture_id = previous.default_capture_id;
    out_snapshot.any_mic_present    = previous.any_mic_present;
    out_snapshot.all_mics_muted     = previous.all_mics_muted;

    if (refresh_endpoint_volumes) {
        auto refresh_ep = [&](std::vector<EndpointInfo>& list, DataFlow flow) noexcept -> HRESULT {
            for (auto& ep : list) {
                for (const auto& c : endpoint_controls_) {
                    if (c.flow == flow && c.endpoint_hash == ep.endpoint_hash &&
                        detail::WideEqualsInsensitive(c.id, ep.id)) {
                        if (c.volume) {
                            float scalar = ep.volume_scalar;
                            HRESULT hr = c.volume->GetMasterVolumeLevelScalar(&scalar);
                            if (FAILED(hr)) return hr;
                            BOOL muted = ep.muted ? TRUE : FALSE;
                            hr = c.volume->GetMute(&muted);
                            if (FAILED(hr)) return hr;
                            ep.volume_scalar = ClampScalar(scalar);
                            ep.muted         = (muted != FALSE);
                        }
                        break;
                    }
                }
            }
            return S_OK;
        };
        HRESULT hr = refresh_ep(out_snapshot.render_endpoints, DataFlow::Render);
        if (FAILED(hr)) return hr;
        hr = refresh_ep(out_snapshot.capture_endpoints, DataFlow::Capture);
        if (FAILED(hr)) return hr;
        if (out_snapshot.any_mic_present) {
            bool all_muted = true;
            for (const auto& cap : out_snapshot.capture_endpoints) {
                if (!cap.muted) { all_muted = false; break; }
            }
            out_snapshot.all_mics_muted = all_muted;
        }
    }

    // Preserve endpoint_controls_, endpoint COM watches, and endpoint meters; rebuild only sessions.
    UnregisterSessionEventWatches(false);
    session_controls_.clear();
    if (meter_slots_.size() > endpoint_meter_count_) {
        meter_slots_.resize(endpoint_meter_count_);
    }
    active_meterable_count_ = 0u;

    std::vector<std::vector<detail::ComPtr<IAudioMeterInformation>>> app_meters;
    std::vector<PassPidCacheEntry> pass_pid_cache;
    pass_pid_cache.reserve(24u);

    HRESULT hr = EnumerateFlowSessions(DataFlow::Render, out_snapshot.apps, app_meters, pass_pid_cache);
    if (FAILED(hr)) return hr;
    hr = EnumerateFlowSessions(DataFlow::Capture, out_snapshot.apps, app_meters, pass_pid_cache);
    if (FAILED(hr)) return hr;

    uint32_t next_peak_slot = endpoint_peak_slots_;
    FinalizeAppsSnapshot(out_snapshot, app_meters, next_peak_slot, app_policy);
    return S_OK;
}

HRESULT AudioTopology::SetEndpointVolume(
    std::wstring_view endpoint_id,
    DataFlow          flow,
    float             scalar,
    MuteOp            mute_op,
    float&            out_actual_scalar,
    bool&             out_actual_muted) noexcept
{
    SR_ASSERT_NOT_RT_THREAD();
    out_actual_scalar = 0.0f;
    out_actual_muted  = false;

    if (endpoint_id.empty()) {
        return E_INVALIDARG;
    }

    const std::wstring short_id = policy::UnpackDeviceId(endpoint_id);
    const uint64_t hash         = HashWideInsensitive(short_id.c_str());

    detail::ComPtr<IAudioEndpointVolume> ep_vol;
    for (const auto& ep : endpoint_controls_) {
        if (ep.flow == flow && ep.endpoint_hash == hash && detail::WideEqualsInsensitive(ep.id, short_id)) {
            ep_vol = ep.volume;
            break;
        }
    }

    if (!ep_vol && enumerator_) {
        detail::ComPtr<IMMDevice> dev;
        if (SUCCEEDED(enumerator_->GetDevice(short_id.c_str(), dev.Put())) && dev) {
            (void)dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, ep_vol.PutVoid());
        }
    }

    if (!ep_vol) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    HRESULT hr = S_OK;
    if (scalar >= 0.0f) {
        const float clamped = ClampScalar(scalar);
        hr = ep_vol->SetMasterVolumeLevelScalar(clamped, &detail::kSonicRouteEventContextGuid);
        if (FAILED(hr)) {
            return hr;
        }
    }

    if (mute_op != MuteOp::Unchanged) {
        bool target_mute = false;
        if (mute_op == MuteOp::Toggle) {
            BOOL cur_muted = FALSE;
            (void)ep_vol->GetMute(&cur_muted);
            target_mute = (cur_muted == FALSE);
        } else {
            target_mute = (mute_op == MuteOp::Mute);
        }
        hr = ep_vol->SetMute(target_mute ? TRUE : FALSE, &detail::kSonicRouteEventContextGuid);
        if (FAILED(hr)) {
            return hr;
        }
    }

    float actual_s = 0.0f;
    if (SUCCEEDED(ep_vol->GetMasterVolumeLevelScalar(&actual_s))) {
        out_actual_scalar = ClampScalar(actual_s);
    }
    BOOL actual_m = FALSE;
    if (SUCCEEDED(ep_vol->GetMute(&actual_m))) {
        out_actual_muted = (actual_m != FALSE);
    }

    return S_OK;
}

HRESULT AudioTopology::SetAppVolume(
    uint32_t pid,
    DataFlow flow,
    float    scalar,
    MuteOp   mute_op,
    float&   out_actual_scalar,
    bool&    out_actual_muted) noexcept
{
    SR_ASSERT_NOT_RT_THREAD();
    out_actual_scalar = 0.0f;
    out_actual_muted  = false;

    const bool is_sys = (pid == 0u);
    bool found        = false;
    HRESULT last_err  = S_OK;

    // Determine reference mute state for Toggle so all sessions of this PID stay synchronized
    bool target_mute_computed = false;
    bool target_mute_value    = false;
    ISimpleAudioVolume* readback_vol = nullptr;

    for (const auto& s : session_controls_) {
        if (s.flow != flow || !s.simple_volume) {
            continue;
        }
        const bool match = is_sys ? s.is_system_sounds : (!s.is_system_sounds && s.pid == pid);
        if (!match) {
            continue;
        }

        found = true;

        if (scalar >= 0.0f) {
            const float clamped = ClampScalar(scalar);
            const HRESULT hr = s.simple_volume->SetMasterVolume(clamped, &detail::kSonicRouteEventContextGuid);
            if (FAILED(hr)) {
                last_err = hr;
                continue;
            }
        }

        if (mute_op != MuteOp::Unchanged) {
            if (!target_mute_computed) {
                if (mute_op == MuteOp::Toggle) {
                    BOOL cur_m = FALSE;
                    (void)s.simple_volume->GetMute(&cur_m);
                    target_mute_value = (cur_m == FALSE);
                } else {
                    target_mute_value = (mute_op == MuteOp::Mute);
                }
                target_mute_computed = true;
            }
            const HRESULT hr = s.simple_volume->SetMute(target_mute_value ? TRUE : FALSE, &detail::kSonicRouteEventContextGuid);
            if (FAILED(hr)) {
                last_err = hr;
                continue;
            }
        }

        if (!readback_vol || s.is_active) {
            readback_vol = s.simple_volume.Get();
        }
    }

    if (!found) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    if (readback_vol) {
        float actual_s = 0.0f;
        if (SUCCEEDED(readback_vol->GetMasterVolume(&actual_s))) {
            out_actual_scalar = ClampScalar(actual_s);
        }
        BOOL actual_m = FALSE;
        if (SUCCEEDED(readback_vol->GetMute(&actual_m))) {
            out_actual_muted = (actual_m != FALSE);
        }
    }
    return last_err;
}

HRESULT AudioTopology::SetGlobalMicMute(MuteOp mute_op, bool& out_all_muted) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    out_all_muted = false;

    if (mute_op == MuteOp::Unchanged) {
        return E_INVALIDARG;
    }

    size_t mic_count   = 0u;
    bool   all_cur_mut = true;
    for (const auto& ep : endpoint_controls_) {
        if (ep.flow != DataFlow::Capture || !ep.volume) {
            continue;
        }
        mic_count += 1u;
        BOOL m = FALSE;
        if (SUCCEEDED(ep.volume->GetMute(&m)) && !m) {
            all_cur_mut = false;
        }
    }

    if (mic_count == 0u) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    const bool target_mute = ComputeTargetMute(mute_op, all_cur_mut);
    HRESULT first_err      = S_OK;
    bool    all_result     = true;

    for (const auto& ep : endpoint_controls_) {
        if (ep.flow != DataFlow::Capture || !ep.volume) {
            continue;
        }
        const HRESULT hr = ep.volume->SetMute(target_mute ? TRUE : FALSE, &detail::kSonicRouteEventContextGuid);
        if (FAILED(hr) && SUCCEEDED(first_err)) {
            first_err = hr;
        }
        BOOL actual_m = FALSE;
        if (SUCCEEDED(ep.volume->GetMute(&actual_m))) {
            if (!actual_m) {
                all_result = false;
            }
        } else {
            all_result = false;
        }
    }

    out_all_muted = all_result;
    return first_err;
}

HRESULT AudioTopology::SamplePeaks(std::atomic<float>* peaks_out, uint32_t max_slots, bool& out_has_signal) noexcept {
    SR_ASSERT_NOT_RT_THREAD();
    out_has_signal = false;
    if (!peaks_out || max_slots == 0u) {
        return S_OK;
    }

    HRESULT fault = S_OK;
    for (const auto& binding : meter_slots_) {
        if (binding.slot >= max_slots) {
            continue;
        }
        float max_peak = 0.0f;
        for (const auto& meter : binding.meters) {
            if (!meter) {
                continue;
            }
            float val = 0.0f;
            const HRESULT hr = meter->GetPeakValue(&val);
            if (SUCCEEDED(hr)) {
                const float clamped = ClampScalar(val);
                if (clamped > max_peak) {
                    max_peak = clamped;
                }
            } else if (detail::IsAudioServiceFault(hr)) {
                if (SUCCEEDED(fault) || fault == AUDCLNT_E_DEVICE_INVALIDATED ||
                    fault == AUDCLNT_E_RESOURCES_INVALIDATED) fault = hr;
            }
        }
        peaks_out[binding.slot].store(max_peak, std::memory_order_relaxed);
        if (max_peak > 0.0005f) {
            out_has_signal = true;
        }
    }

    return fault;
}

} // namespace sr::audio::topology
