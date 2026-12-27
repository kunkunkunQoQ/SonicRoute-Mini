#include "sr_test_kit.hpp"

#include "realtime/mirror_engine.hpp"
#include "internal/com_runtime.hpp"
#include "topology/audio_topology.hpp"
#include <mmdeviceapi.h>

#include <atomic>
#include <array>
#include <algorithm>

namespace {
using namespace sr::audio;
using namespace sr::audio::rt;

EndpointInfo Endpoint(const wchar_t* id, uint32_t rate = 48000u, bool is_default = false) {
    EndpointInfo ep{};
    ep.id = id;
    ep.endpoint_hash = HashWideInsensitive(id);
    ep.sample_rate_hz = rate;
    ep.channels = 2;
    ep.is_default_console = is_default;
    return ep;
}

SR_TEST(Hotplug, DetectSameIdBounceAndFormatChangeWithoutResettingPeers) {
    topology::EndpointTransitions changes;
    AudioSnapshot before, after;
    before.render_endpoints = {Endpoint(L"usb"), Endpoint(L"speakers")};
    after.render_endpoints = before.render_endpoints;
    changes.Removed(L"USB");
    changes.Removed(L"usb");
    auto delta = changes.Collect(before, after);
    SR_REQUIRE_EQ(delta.arrived.size(), 1u);
    SR_EXPECT_EQ(delta.arrived.front(), L"usb");
    SR_EXPECT_EQ(delta.invalidated.size(), 1u);
    after.render_endpoints[0].volume_scalar = 0.3f;
    after.render_endpoints[1].is_default_console = true;
    SR_EXPECT_TRUE(changes.Collect(before, after).invalidated.empty());
    after.render_endpoints[0].sample_rate_hz = 44100;
    delta = changes.Collect(before, after);
    SR_EXPECT_TRUE(delta.arrived.empty());
    SR_REQUIRE_EQ(delta.invalidated.size(), 1u);
    SR_EXPECT_EQ(delta.invalidated.front(), L"usb");
    after.render_endpoints.erase(after.render_endpoints.begin());
    delta = changes.Collect(before, after);
    SR_EXPECT_TRUE(delta.arrived.empty());
    SR_EXPECT_EQ(delta.invalidated.size(), 1u);
    delta = changes.Collect(after, before);
    SR_REQUIRE_EQ(delta.arrived.size(), 1u);
    SR_EXPECT_EQ(delta.arrived.front(), L"usb");
}

struct Device {
    std::atomic<unsigned> opens{0}, writes{0}, bad_buffers{0}, starts{0};
    std::atomic<unsigned> rate{48000}, channels{2};
    std::atomic<bool> reject_event{false}, fail_start{false}, invalidate{false};
};

struct Rig {
    Device a, b, source;
    std::atomic<bool> silence{false};
    static inline Rig* current = nullptr;
    Rig() { current = this; }
    ~Rig() { current = nullptr; }
};

// Real capture/render workers, packet pool, DSP and WASAPI setup code. Only
// the endpoints are replaced. No hardware, system volume or default changes.
class Stream final : public IAudioClient, public IAudioCaptureClient, public IAudioRenderClient {
    std::atomic<ULONG> refs_{1};
    Device& device_;
    const UINT32 rate_, channels_;
    bool initialized_ = false;
    ULONGLONG last_ = 0;
    std::array<float, 4097> samples_{};
public:
    explicit Stream(Device& device) : device_(device), rate_(device.rate), channels_(device.channels) {
        ++device_.opens;
    }

    STDMETHODIMP QueryInterface(REFIID, void** obj) override { *obj = nullptr; return E_NOINTERFACE; }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto refs = --refs_;
        if (!refs) delete this;
        return refs;
    }
    STDMETHODIMP Initialize(AUDCLNT_SHAREMODE, DWORD flags, REFERENCE_TIME, REFERENCE_TIME,
                            const WAVEFORMATEX*, LPCGUID) override {
        if (initialized_) return AUDCLNT_E_ALREADY_INITIALIZED;
        if (flags && !device_.reject_event) return E_NOTIMPL;
        initialized_ = true;
        return S_OK;
    }
    STDMETHODIMP SetEventHandle(HANDLE) override { return E_NOTIMPL; }
    STDMETHODIMP GetBufferSize(UINT32* frames) override { *frames = rate_ / 100u; return S_OK; }
    STDMETHODIMP GetStreamLatency(REFERENCE_TIME* latency) override { *latency = 100000; return S_OK; }
    STDMETHODIMP GetCurrentPadding(UINT32* padding) override {
        if (device_.invalidate.exchange(false)) return AUDCLNT_E_DEVICE_INVALIDATED;
        *padding = 0;
        return S_OK;
    }
    STDMETHODIMP IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) override {
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    STDMETHODIMP GetMixFormat(WAVEFORMATEX** out) override {
        *out = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(sizeof(WAVEFORMATEX)));
        if (!*out) return E_OUTOFMEMORY;
        **out = WAVEFORMATEX{WAVE_FORMAT_IEEE_FLOAT, static_cast<WORD>(channels_), rate_,
            rate_ * channels_ * 4u, static_cast<WORD>(channels_ * 4u), 32, 0};
        return S_OK;
    }
    STDMETHODIMP GetDevicePeriod(REFERENCE_TIME* period, REFERENCE_TIME* min) override {
        *period = *min = 100000;
        return S_OK;
    }
    STDMETHODIMP Start() override {
        ++device_.starts;
        return device_.fail_start ? AUDCLNT_E_DEVICE_INVALIDATED : S_OK;
    }
    STDMETHODIMP Stop() override { return S_OK; }
    STDMETHODIMP Reset() override { return S_OK; }
    STDMETHODIMP GetService(REFIID iid, void** obj) override {
        if (iid != __uuidof(IAudioRenderClient)) return E_NOINTERFACE;
        *obj = static_cast<IAudioRenderClient*>(this);
        AddRef();
        return S_OK;
    }

    STDMETHODIMP GetNextPacketSize(UINT32* frames) override {
        *frames = GetTickCount64() - last_ >= 5 ? 480u : 0u;
        return S_OK;
    }
    STDMETHODIMP GetBuffer(BYTE** data, UINT32* frames, DWORD* flags, UINT64* pos, UINT64* qpc) override {
        last_ = GetTickCount64();
        *frames = 480;
        *pos = *qpc = 0;
        *flags = Rig::current->silence ? AUDCLNT_BUFFERFLAGS_SILENT : 0;
        for (unsigned i = 0; i < *frames; ++i) {
            samples_[2u * i] = 0.125f;
            samples_[2u * i + 1u] = 0.375f;
        }
        *data = reinterpret_cast<BYTE*>(samples_.data());
        return S_OK;
    }
    STDMETHODIMP ReleaseBuffer(UINT32) override { return S_OK; }
    STDMETHODIMP GetBuffer(UINT32 frames, BYTE** data) override {
        if (frames * channels_ >= samples_.size()) return E_INVALIDARG;
        samples_[frames * channels_] = -5.0f;
        *data = reinterpret_cast<BYTE*>(samples_.data());
        return S_OK;
    }
    STDMETHODIMP ReleaseBuffer(UINT32 frames, DWORD flags) override {
        if (samples_[frames * channels_] != -5.0f) ++device_.bad_buffers;
        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && frames > 0 && samples_[0] > 0.0f) {
            const float expected = channels_ == 1u ? 0.25f : 0.125f;
            if (std::fabs(samples_[0] - expected) > 0.001f) ++device_.bad_buffers;
            ++device_.writes;
        }
        return S_OK;
    }
};

ProcessLoopbackSession Capture(uint32_t, bool, HANDLE, HANDLE) noexcept {
    ProcessLoopbackSession result;
    auto* stream = new Stream(Rig::current->source);
    result.client.Reset(stream);
    stream->AddRef();
    result.capture_client.Reset(stream);
    result.hr = S_OK;
    result.event_driven = false;
    return result;
}

HRESULT Render(const std::wstring& id, RtComPtr<IAudioClient>& client) noexcept {
    client.Reset(new Stream(id == L"A" ? Rig::current->a : Rig::current->b));
    return S_OK;
}

bool Until(auto predicate, DWORD timeout = 1500u) {
    const auto deadline = GetTickCount64() + timeout;
    do {
        if (predicate()) return true;
        Sleep(5);
    } while (GetTickCount64() < deadline);
    return predicate();
}

uint64_t Start(MirrorEngine& engine, const wchar_t* id, bool muted = false, DWORD pid = GetCurrentProcessId()) {
    MirrorSpec spec{};
    spec.target_pid = pid;
    spec.target_device_id = id;
    spec.avoid_native_output = true;
    spec.muted = muted;
    uint64_t mirror = 0;
    SR_REQUIRE_EQ(engine.StartMirror(spec, mirror), Status::Ok);
    return mirror;
}

SR_TEST(Hotplug, PlayingPeerSurvivesDisconnectReplugFormatAndNativeTakeover) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    Rig rig;
    MirrorEngine engine(45u, {Capture, Render});
    const auto a = Start(engine, L"A");
    Start(engine, L"B");
    AudioSnapshot snap;
    snap.render_endpoints = {Endpoint(L"A"), Endpoint(L"B")};
    engine.ReconcileEndpoints(snap, {});
    SR_REQUIRE(Until([&] { return rig.a.writes >= 3 && rig.b.writes >= 3; }));
    MirrorStats s{};
    const auto state = [&]() { engine.GetMirrorStats(a, s); return s.state; };
    for (unsigned i = 0; i < 4; ++i) {
        snap.render_endpoints = {Endpoint(L"B")};
        engine.ReconcileEndpoints(snap, {L"A"});
        SR_REQUIRE(Until([&] { return state() == SR_MIRROR_STATE_FAULTED; }));
        const auto writes = rig.a.writes.load();
        const auto opens = rig.a.opens.load();
        const auto peer = rig.b.writes.load();
        SR_REQUIRE(Until([&] { return rig.b.writes >= peer + 3; }));
        SR_EXPECT_EQ(rig.a.opens.load(), opens);
        SR_EXPECT_EQ(rig.a.writes.load(), writes);
        rig.a.rate = i % 2 ? 96000u : 44100u;
        snap.render_endpoints.push_back(Endpoint(L"A", rig.a.rate));
        engine.ReconcileEndpoints(snap, {L"A"});
        SR_REQUIRE(Until([&] { return rig.a.writes > writes; }));
        SR_EXPECT_EQ(rig.a.opens.load(), opens + 1u);
    }
    snap.apps.emplace_back();
    snap.apps[0].pid = GetCurrentProcessId();
    snap.apps[0].active_render_ids = {L"a"};
    engine.ReconcileEndpoints(snap, {});
    SR_REQUIRE(Until([&] { return state() == SR_MIRROR_STATE_RECOVERING && s.last_hr == S_FALSE; }));
    const auto writes = rig.a.writes.load();
    snap.apps[0].active_render_ids = {L"native"};
    engine.ReconcileEndpoints(snap, {});
    SR_REQUIRE(Until([&] { return rig.a.writes > writes; }));
    const auto old = rig.a.opens.load();
    rig.a.invalidate = true;
    SR_REQUIRE(Until([&] { return rig.a.opens > old && state() == SR_MIRROR_STATE_RUNNING; }));
    SR_EXPECT_EQ(rig.a.bad_buffers.load(), 0u);
    SR_EXPECT_EQ(rig.b.bad_buffers.load(), 0u);
    SR_EXPECT_EQ(rig.source.opens.load(), 1u);
    SR_EXPECT_EQ(rig.b.opens.load(), 1u);
}

SR_TEST(Hotplug, DefaultAliasAndAllOffline) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    Rig rig;
    MirrorEngine engine(45u, {Capture, Render});
    Start(engine, L"A");
    const auto follow = Start(engine, L"");
    AudioSnapshot snap;
    snap.render_endpoints = {Endpoint(L"A", 48000, true)};
    engine.ReconcileEndpoints(snap, {});
    MirrorStats stats{};
    SR_REQUIRE(Until([&] { engine.GetMirrorStats(follow, stats); return stats.last_hr == S_FALSE && rig.a.writes > 1; }));
    snap.render_endpoints.clear();
    engine.ReconcileEndpoints(snap, {L"A"});
    SR_REQUIRE(Until([&] { engine.GetMirrorStats(follow, stats); return stats.state == SR_MIRROR_STATE_FAULTED; }));
    Sleep(200);
    SR_EXPECT_EQ(rig.source.opens.load(), 1u);
    snap.render_endpoints = {Endpoint(L"A"), Endpoint(L"B", 48000, true)};
    engine.ReconcileEndpoints(snap, {L"A", L"B"});
    SR_REQUIRE(Until([&] { return rig.source.opens == 2u && rig.b.writes > 1; }));
    const auto opens = rig.b.opens.load();
    snap.render_endpoints[1] = Endpoint(L"C", 48000, true);
    engine.ReconcileEndpoints(snap, {});
    SR_REQUIRE(Until([&] { return rig.b.opens > opens; }));
}

SR_TEST(Hotplug, FailedStartBacksOffAndSilenceDoesNotRestart) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    Rig rig;
    rig.a.fail_start = true;
    MirrorEngine engine(45u, {Capture, Render});
    Start(engine, L"A");
    SR_REQUIRE(Until([&] { return rig.a.starts.load() > 0u; }));
    Sleep(340);
    SR_EXPECT_TRUE(rig.a.starts.load() <= 3u);
    rig.a.fail_start = false;
    SR_REQUIRE(Until([&] { return rig.a.writes > 1; }));
    rig.silence = true;
    Sleep(850);
    const auto starts = rig.a.starts.load();
    Sleep(250);
    SR_EXPECT_EQ(rig.a.starts.load(), starts);
    rig.silence = false;
    SR_REQUIRE(Until([&] { return rig.a.starts > starts; }));
}

SR_TEST(Hotplug, MonoAndHighRateRendering) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    Rig rig;
    rig.a.rate = 16000;
    rig.a.channels = 1;
    rig.b.rate = 192000;
    MirrorEngine engine(45u, {Capture, Render});
    Start(engine, L"A");
    Start(engine, L"B");
    Until([&] { return rig.a.writes > 1 && rig.b.writes > 1; }, 800);
    SR_EXPECT_TRUE(rig.a.writes > 1);
    SR_EXPECT_TRUE(rig.b.writes > 1);
    SR_EXPECT_EQ(rig.a.bad_buffers.load(), 0u);
    SR_EXPECT_EQ(rig.b.bad_buffers.load(), 0u);
}

SR_TEST(Hotplug, EventHandleFailureRequiresFreshClient) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    Rig rig;
    rig.a.reject_event = true;
    MirrorEngine engine(45u, {Capture, Render});
    Start(engine, L"A");
    SR_REQUIRE(Until([&] { return rig.a.writes > 1; }, 800u));
    SR_EXPECT_EQ(rig.a.opens.load(), 2u);
}

SR_TEST(Hotplug, SiblingPidAvoidNativeOutputAndInitialPreReconcile) {
    if (!MirrorEngine::IsProcessLoopbackSupported()) return;
    Rig rig;
    MirrorEngine engine(45u, {Capture, Render});

    // Sibling PID plays natively on endpoint "A": starting mirror with initial_snapshot must
    // immediately park with S_FALSE before spawning a single render write (zero duplicate burst).
    AudioSnapshot snap;
    snap.render_endpoints = {Endpoint(L"A")};
    AppAudioInfo sib_app{};
    sib_app.pid = 999999u;
    sib_app.sibling_pids = {GetCurrentProcessId()};
    sib_app.active_render_ids = {L"A"};
    snap.apps.push_back(sib_app);

    MirrorSpec spec{};
    spec.target_pid          = GetCurrentProcessId();
    spec.target_device_id    = L"A";
    spec.avoid_native_output = true;
    uint64_t mirror_id       = 0u;
    SR_REQUIRE_EQ(engine.StartMirror(spec, mirror_id, &snap), Status::Ok);

    MirrorStats st{};
    SR_REQUIRE(Until([&] {
        engine.GetMirrorStats(mirror_id, st);
        return st.state == SR_MIRROR_STATE_RECOVERING && st.last_hr == S_FALSE;
    }));
    SR_EXPECT_EQ(rig.a.opens.load(), 0u);
    SR_EXPECT_EQ(rig.a.writes.load(), 0u);

    // Once sibling moves to another endpoint, mirror unparks and starts rendering cleanly.
    snap.apps[0].active_render_ids = {L"other"};
    engine.ReconcileEndpoints(snap, {});
    SR_REQUIRE(Until([&] { return rig.a.writes.load() > 1u; }));
}

// Explicit opt-in only. Use two virtual playback endpoints, both mirrors muted.
// Keep the marker process separate so reopening a mirror cannot change the
// captured process's own set of audio sessions.
void LiveMarker() {
    wchar_t one[512]{};
    const auto n = GetEnvironmentVariableW(L"MINI_TEST_RENDER_A", one, 512);
    SR_REQUIRE(n && n < 512);
    SR_REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    struct ComCleanup { ~ComCleanup() { CoUninitialize(); } } cleanup;
    RtComPtr<IMMDeviceEnumerator> enumerator;
    RtComPtr<IMMDevice> endpoint;
    RtComPtr<IAudioClient> source;
    RtComPtr<IAudioRenderClient> output;
    SR_REQUIRE(SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                         __uuidof(IMMDeviceEnumerator), enumerator.PutVoid())));
    SR_REQUIRE(SUCCEEDED(enumerator->GetDevice(one, endpoint.Put())));
    SR_REQUIRE(SUCCEEDED(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, source.PutVoid())));
    NegotiatedRenderFormat fmt{};
    SR_REQUIRE(SUCCEEDED(NegotiateRenderFormat(source.Get(), fmt)) && fmt.is_float32);
    SR_REQUIRE(SUCCEEDED(source->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST,
                                          400000, 0, fmt.wave_format.ptr, nullptr)));
    SR_REQUIRE(SUCCEEDED(source->GetService(__uuidof(IAudioRenderClient), output.PutVoid())));
    UINT32 size = 0;
    SR_REQUIRE(SUCCEEDED(source->GetBufferSize(&size)) && size);
    SR_REQUIRE(SUCCEEDED(source->Start()));
    const auto play = [&](DWORD duration_ms) {
        const auto end = GetTickCount64() + duration_ms;
        while (GetTickCount64() < end) {
            UINT32 padding = 0;
            SR_REQUIRE(SUCCEEDED(source->GetCurrentPadding(&padding)) && padding <= size);
            const UINT32 count = size - padding;
            if (count) {
                BYTE* buf = nullptr;
                SR_REQUIRE(SUCCEEDED(output->GetBuffer(count, &buf)) && buf);
                for (UINT32 i = 0; i < count; ++i) {
                    const float v = (i & 8u) ? 4.0e-7f : -4.0e-7f;
                    std::fill_n(reinterpret_cast<float*>(buf) + i * fmt.channels, fmt.channels, v);
                }
                SR_REQUIRE(SUCCEEDED(output->ReleaseBuffer(count, 0)));
            }
            Sleep(4);
        }
    };
    play(7000);
    source->Stop();
}

void LivePair() {
    wchar_t one[512]{}, two[512]{}, file[1024]{};
    const auto n = GetEnvironmentVariableW(L"MINI_TEST_RENDER_A", one, 512);
    const auto m = GetEnvironmentVariableW(L"MINI_TEST_RENDER_B", two, 512);
    SR_REQUIRE(n && n < 512 && m && m < 512 && _wcsicmp(one, two) != 0);
    const auto len = GetModuleFileNameW(nullptr, file, 1024);
    SR_REQUIRE(len && len < 1024);
    PROCESS_INFORMATION pi{};
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t command[] = L"sr_tests.exe --filter=Live.Marker";
    SR_REQUIRE(CreateProcessW(file, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &si, &pi));
    detail::HandleGuard child(pi.hProcess);
    CloseHandle(pi.hThread);
    MirrorEngine engine;
    const auto a = Start(engine, one, true, pi.dwProcessId);
    const auto b = Start(engine, two, true, pi.dwProcessId);
    AudioSnapshot snap;
    snap.render_endpoints = {Endpoint(one), Endpoint(two)};
    engine.ReconcileEndpoints(snap, {});
    const auto read = [&](uint64_t id) {
        MirrorStats s{};
        SR_REQUIRE_EQ(engine.GetMirrorStats(id, s), Status::Ok);
        std::printf("sink %llu: state %u hr %08x captured %llu rendered %llu underruns %u overruns %u\n",
                    id, s.state, static_cast<unsigned>(s.last_hr), s.frames_captured, s.frames_rendered,
                    s.underruns, s.overruns);
        return s;
    };
    Sleep(2500);
    auto first = read(a);
    auto second = read(b);
    SR_REQUIRE(first.frames_rendered > 0 && second.frames_rendered > 0);
    snap.render_endpoints.pop_back();
    engine.ReconcileEndpoints(snap, {two});
    Sleep(750);
    const auto off = read(b);
    SR_EXPECT_EQ(off.state, static_cast<uint32_t>(SR_MIRROR_STATE_FAULTED));
    SR_EXPECT_TRUE(read(a).frames_rendered > first.frames_rendered);
    Sleep(250);
    SR_EXPECT_EQ(read(b).frames_rendered, off.frames_rendered);
    snap.render_endpoints.push_back(Endpoint(two));
    engine.ReconcileEndpoints(snap, {two});
    Sleep(2500);
    SR_EXPECT_TRUE(read(a).frames_rendered > first.frames_rendered);
    SR_EXPECT_TRUE(read(b).frames_rendered > off.frames_rendered);
    engine.StopAll();
    SR_REQUIRE_EQ(WaitForSingleObject(child.Get(), 3000), DWORD{WAIT_OBJECT_0});
    DWORD status = 1;
    SR_REQUIRE(GetExitCodeProcess(child.Get(), &status));
    SR_EXPECT_EQ(status, 0u);
}

const bool live_enabled = [] {
    if (GetEnvironmentVariableW(L"MINI_TEST_RENDER_A", nullptr, 0)) {
        if (wcsstr(GetCommandLineW(), L"--filter=Live.Marker")) {
            sr::test::Registry().push_back({"Live", "Marker", LiveMarker});
        } else {
            sr::test::Registry().push_back({"Live", "MutedWasapiPair", LivePair});
        }
        return true;
    }
    return false;
}();
} // namespace
