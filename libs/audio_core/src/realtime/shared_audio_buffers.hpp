#pragma once

#include <cstdint>
#include <string_view>

#include <audioclient.h>
#include <mmreg.h>
#include <windows.h>

namespace sr::audio::rt {

// Lightweight zero-WRL RAII wrapper for COM interfaces (local to realtime/)
template <typename T>
class RtComPtr {
public:
    RtComPtr() noexcept = default;
    explicit RtComPtr(T* ptr) noexcept : ptr_(ptr) {}
    RtComPtr(const RtComPtr& o) noexcept : ptr_(o.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    RtComPtr(RtComPtr&& o) noexcept : ptr_(o.ptr_) { o.ptr_ = nullptr; }
    ~RtComPtr() noexcept { Reset(); }

    RtComPtr& operator=(const RtComPtr& o) noexcept {
        if (this != &o) {
            Reset();
            ptr_ = o.ptr_;
            if (ptr_) ptr_->AddRef();
        }
        return *this;
    }
    RtComPtr& operator=(RtComPtr&& o) noexcept {
        if (this != &o) {
            Reset();
            ptr_   = o.ptr_;
            o.ptr_ = nullptr;
        }
        return *this;
    }

    void Reset(T* p = nullptr) noexcept {
        if (ptr_) {
            ptr_->Release();
        }
        ptr_ = p;
    }

    T*  Get() const noexcept { return ptr_; }
    T*  operator->() const noexcept { return ptr_; }
    T** Put() noexcept {
        Reset();
        return &ptr_;
    }
    void** PutVoid() noexcept {
        Reset();
        return reinterpret_cast<void**>(&ptr_);
    }
    T* Detach() noexcept {
        T* p = ptr_;
        ptr_ = nullptr;
        return p;
    }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    T* ptr_ = nullptr;
};

struct CoTaskWaveFormat {
    WAVEFORMATEX* ptr = nullptr;

    CoTaskWaveFormat() noexcept = default;
    ~CoTaskWaveFormat() noexcept { Reset(); }
    CoTaskWaveFormat(const CoTaskWaveFormat&) = delete;
    CoTaskWaveFormat& operator=(const CoTaskWaveFormat&) = delete;

    CoTaskWaveFormat(CoTaskWaveFormat&& o) noexcept : ptr(o.ptr) { o.ptr = nullptr; }
    CoTaskWaveFormat& operator=(CoTaskWaveFormat&& o) noexcept {
        if (this != &o) {
            Reset();
            ptr   = o.ptr;
            o.ptr = nullptr;
        }
        return *this;
    }

    void Reset(WAVEFORMATEX* p = nullptr) noexcept {
        if (ptr) {
            CoTaskMemFree(ptr);
        }
        ptr = p;
    }
};

struct NegotiatedRenderFormat {
    CoTaskWaveFormat wave_format;
    uint32_t         sample_rate_hz  = 48000u;
    uint16_t         channels        = 2u;
    uint16_t         bits_per_sample = 32u;
    bool             is_float32      = true;
    bool             is_pcm16        = false;
};

struct SharedRenderInitResult {
    HRESULT  hr                    = E_FAIL;
    uint32_t buffer_frames         = 0u;
    uint32_t period_frames         = 0u;
    uint32_t default_period_frames = 0u;
    double   latency_ms            = 0.0;
    bool     used_audio_client3    = false;
    bool     used_event_callback   = false;
    bool     short_period_degraded = false;
    bool     retry_without_event   = false;
    bool     retry_default_period  = false;
};

// Mono/stereo PCM16 or Float32, and 4/6/8-ch Float32 up to 192 kHz.
HRESULT NegotiateRenderFormat(IAudioClient* client, NegotiatedRenderFormat& out_fmt) noexcept;

// Initializes shared-mode render IAudioClient using IAudioClient3 period ladder (3 ms -> 5 ms -> engine default)
// with fallback to IAudioClient::Initialize and endpoint silent-probe cache integration.
SharedRenderInitResult InitializeSharedRenderClient(
    IAudioClient*       client,
    std::wstring_view   endpoint_id,
    const WAVEFORMATEX* fmt,
    HANDLE              render_event) noexcept;

// Silent short-period loopback/render health verification + endpoint probe cache.
bool VerifyShortPeriodLoopback(
    IAudioClient*     client,
    std::wstring_view endpoint_id,
    uint32_t          period_frames,
    uint32_t          default_period_frames) noexcept;

void InvalidateEndpointProbeCache(std::wstring_view endpoint_id) noexcept;
void ClearAllEndpointProbeCache() noexcept;

} // namespace sr::audio::rt
