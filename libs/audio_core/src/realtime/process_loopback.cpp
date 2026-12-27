#include "process_loopback.hpp"

#include <atomic>
#include <cstring>

#include <mmdeviceapi.h>
#include <objbase.h>
#include <propidl.h>

#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#endif

#ifndef VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK
#define VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
typedef enum PROCESS_LOOPBACK_MODE {
    PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0,
    PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1
} PROCESS_LOOPBACK_MODE;
typedef struct AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
    DWORD                 TargetProcessId;
    PROCESS_LOOPBACK_MODE ProcessLoopbackMode;
} AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS;
typedef enum AUDIOCLIENT_ACTIVATION_TYPE {
    AUDIOCLIENT_ACTIVATION_TYPE_DEFAULT          = 0,
    AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
} AUDIOCLIENT_ACTIVATION_TYPE;
typedef struct AUDIOCLIENT_ACTIVATION_PARAMS {
    AUDIOCLIENT_ACTIVATION_TYPE ActivationType;
    union {
        AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams;
    } DUMMYUNIONNAME;
} AUDIOCLIENT_ACTIVATION_PARAMS;
#endif

namespace sr::audio::rt {

namespace {

using ActivateAudioInterfaceAsyncFn = HRESULT(WINAPI*)(
    LPCWSTR                                    deviceInterfacePath,
    REFIID                                     riid,
    PROPVARIANT*                               activationParams,
    IActivateAudioInterfaceCompletionHandler*  completionHandler,
    IActivateAudioInterfaceAsyncOperation**    activationOperation);

using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);

std::atomic<uint32_t> g_cached_os_build{0u};

uint32_t QueryOsBuildFast() noexcept {
    const uint32_t cached = g_cached_os_build.load(std::memory_order_acquire);
    if (cached != 0u) {
        return cached;
    }
    uint32_t build = 0u;
    HMODULE ntdll  = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (fn) {
            RTL_OSVERSIONINFOW osv{};
            osv.dwOSVersionInfoSize = sizeof(osv);
            if (fn(&osv) == 0) {
                build = osv.dwBuildNumber;
            }
        }
    }
    if (build != 0u) {
        g_cached_os_build.store(build, std::memory_order_release);
    }
    return build;
}

ActivateAudioInterfaceAsyncFn ResolveActivateAudioInterfaceAsync() noexcept {
    static std::atomic<void*> g_fn{nullptr};
    void* p = g_fn.load(std::memory_order_acquire);
    if (p) {
        return reinterpret_cast<ActivateAudioInterfaceAsyncFn>(p);
    }

    HMODULE mod = GetModuleHandleW(L"mmdevapi.dll");
    if (!mod) {
        mod = LoadLibraryExW(L"mmdevapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!mod) {
        return nullptr;
    }

    FARPROC proc = GetProcAddress(mod, "ActivateAudioInterfaceAsync");
    if (proc) {
        g_fn.store(reinterpret_cast<void*>(proc), std::memory_order_release);
    }
    return reinterpret_cast<ActivateAudioInterfaceAsyncFn>(proc);
}

// Hand-written COM completion handler implementing IActivateAudioInterfaceCompletionHandler + IAgileObject.
class LoopbackActivationHandler final
    : public IActivateAudioInterfaceCompletionHandler
    , public IAgileObject {
public:
    explicit LoopbackActivationHandler(HANDLE owned_done_event) noexcept
        : done_event_(owned_done_event) {}

    HANDLE DoneEvent() const noexcept { return done_event_; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) ||
            IsEqualIID(riid, __uuidof(IActivateAudioInterfaceCompletionHandler))) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, __uuidof(IAgileObject))) {
            *ppv = static_cast<IAgileObject*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const ULONG n = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (n == 0u) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) noexcept override {
        HRESULT hr_res = E_FAIL;
        IUnknown* unk  = nullptr;
        if (op) {
            const HRESULT hr_get = op->GetActivateResult(&hr_res, &unk);
            if (FAILED(hr_get)) {
                hr_res = hr_get;
            }
        }
        activate_hr_.store(hr_res, std::memory_order_release);
        if (unk) {
            IAudioClient* ac = nullptr;
            if (SUCCEEDED(unk->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void**>(&ac)))) {
                client_.Reset(ac);
            }
            unk->Release();
        }
        if (done_event_) {
            SetEvent(done_event_);
        }
        return S_OK;
    }

    HRESULT ActivateHr() const noexcept {
        return activate_hr_.load(std::memory_order_acquire);
    }

    RtComPtr<IAudioClient> TakeClient() noexcept {
        return RtComPtr<IAudioClient>(client_.Detach());
    }

private:
    ~LoopbackActivationHandler() noexcept {
        if (done_event_) {
            CloseHandle(done_event_);
            done_event_ = nullptr;
        }
    }

    std::atomic<ULONG>     ref_count_{1u};
    std::atomic<HRESULT>   activate_hr_{E_FAIL};
    HANDLE                 done_event_ = nullptr;
    RtComPtr<IAudioClient> client_;
};

HRESULT ActivateProcessLoopbackClient(
    uint32_t                target_pid,
    bool                    include_tree,
    HANDLE                  cancel_event,
    RtComPtr<IAudioClient>& out_client) noexcept {
    out_client.Reset();

    ActivateAudioInterfaceAsyncFn activate_fn = ResolveActivateAudioInterfaceAsync();
    if (!activate_fn) {
        return E_NOTIMPL;
    }

    HANDLE done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done_event) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    auto* handler = new (std::nothrow) LoopbackActivationHandler(done_event);
    if (!handler) {
        CloseHandle(done_event);
        return E_OUTOFMEMORY;
    }

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType                                    = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId             = target_pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode         = include_tree
                                                                   ? PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE
                                                                   : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT prop{};
    prop.vt                = VT_BLOB;
    prop.blob.cbSize       = sizeof(params);
    prop.blob.pBlobData    = reinterpret_cast<BYTE*>(&params);

    RtComPtr<IActivateAudioInterfaceAsyncOperation> async_op;
    HRESULT hr = activate_fn(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient),
        &prop,
        handler,
        async_op.Put());

    if (SUCCEEDED(hr)) {
        HANDLE waits[2]   = {handler->DoneEvent(), cancel_event};
        const DWORD count = (cancel_event != nullptr) ? 2u : 1u;
        const DWORD wr    = WaitForMultipleObjects(count, waits, FALSE, 5000u);
        if (wr == WAIT_OBJECT_0) {
            hr = handler->ActivateHr();
            if (SUCCEEDED(hr)) {
                out_client = handler->TakeClient();
                if (!out_client) {
                    hr = E_NOINTERFACE;
                }
            }
        } else if (wr == WAIT_OBJECT_0 + 1u) {
            hr = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        } else {
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
    }

    handler->Release();
    return hr;
}

WAVEFORMATEX MakeLoopbackFormat(bool is_float32) noexcept {
    WAVEFORMATEX wf{};
    wf.wFormatTag      = is_float32 ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    wf.nChannels       = 2u;
    wf.nSamplesPerSec  = 48000u;
    wf.wBitsPerSample  = is_float32 ? 32u : 16u;
    wf.nBlockAlign     = static_cast<WORD>(wf.nChannels * (wf.wBitsPerSample / 8u));
    wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
    wf.cbSize          = 0u;
    return wf;
}

} // namespace

bool IsProcessLoopbackOsSupported() noexcept {
    return QueryOsBuildFast() >= 20348u;
}

ProcessLoopbackSession CreateProcessLoopbackCapture(
    uint32_t target_pid,
    bool     include_tree,
    HANDLE   capture_event,
    HANDLE   cancel_event) noexcept {
    ProcessLoopbackSession session{};

    if (target_pid == 0u) {
        session.hr = E_INVALIDARG;
        return session;
    }
    if (!IsProcessLoopbackOsSupported()) {
        session.hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        return session;
    }

    struct LadderRung {
        bool           is_float32;
        bool           use_event;
        REFERENCE_TIME buffer_hns;
    };

    // Strict fallback initialization ladder — NEVER uses AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM!
    static constexpr LadderRung kLadder[] = {
        {true,  true,  0},       // Rung 0: Float32 48kHz Event (0 ms)
        {true,  true,  200000},  // Rung 1: Float32 48kHz Event (20 ms)
        {false, true,  0},       // Rung 2: PCM16   48kHz Event (0 ms)
        {false, true,  200000},  // Rung 3: PCM16   48kHz Event (20 ms)
        {true,  false, 200000},  // Rung 4: Float32 48kHz Polling (20 ms)
        {false, false, 200000},  // Rung 5: PCM16   48kHz Polling (20 ms)
    };

    RtComPtr<IAudioClient> client;
    HRESULT last_hr = ActivateProcessLoopbackClient(target_pid, include_tree, cancel_event, client);
    if (FAILED(last_hr) || !client) {
        session.hr = FAILED(last_hr) ? last_hr : E_FAIL;
        return session;
    }

    for (uint32_t rung = 0; rung < sizeof(kLadder) / sizeof(kLadder[0]); ++rung) {
        const LadderRung& cfg = kLadder[rung];
        if (cfg.use_event && !capture_event) {
            continue;
        }

        if (!client) {
            last_hr = ActivateProcessLoopbackClient(target_pid, include_tree, cancel_event, client);
            if (FAILED(last_hr) || !client) {
                break;
            }
        }

        const WAVEFORMATEX wf = MakeLoopbackFormat(cfg.is_float32);
        DWORD flags           = AUDCLNT_STREAMFLAGS_LOOPBACK;
        if (cfg.use_event) {
            flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        }

        HRESULT hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            flags,
            cfg.buffer_hns,
            0,
            &wf,
            nullptr);

        const bool initialized = SUCCEEDED(hr);
        if (initialized && cfg.use_event) {
            hr = client->SetEventHandle(capture_event);
            if (FAILED(hr)) {
                // Client is already initialized: drop it immediately so the next ladder rung
                // activates a fresh IAudioClient instead of hitting AUDCLNT_E_ALREADY_INITIALIZED.
                client.Reset();
            }
        }

        if (SUCCEEDED(hr)) {
            RtComPtr<IAudioCaptureClient> cap;
            hr = client->GetService(__uuidof(IAudioCaptureClient), cap.PutVoid());
            if (SUCCEEDED(hr) && cap) {
                UINT32 buf_frames = 0u;
                (void)client->GetBufferSize(&buf_frames);

                session.client         = RtComPtr<IAudioClient>(client.Detach());
                session.capture_client = RtComPtr<IAudioCaptureClient>(cap.Detach());
                session.capture_event  = cfg.use_event ? capture_event : nullptr;
                session.hr             = S_OK;
                session.sample_rate_hz = 48000u;
                session.channels       = 2u;
                session.is_float32     = cfg.is_float32;
                session.is_pcm16       = !cfg.is_float32;
                session.event_driven   = cfg.use_event;
                session.buffer_frames  = buf_frames;
                session.ladder_rung    = rung;
                return session;
            }
            // Client already initialized but GetService failed -> drop and re-activate on next rung
            client.Reset();
        } else if (hr == AUDCLNT_E_ALREADY_INITIALIZED) {
            client.Reset();
        } else if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING || hr == E_ACCESSDENIED) {
            last_hr = hr;
            break;
        }

        last_hr = hr;
    }

    session.hr = last_hr;
    return session;
}

} // namespace sr::audio::rt
