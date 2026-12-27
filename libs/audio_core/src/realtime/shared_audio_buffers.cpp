#include "shared_audio_buffers.hpp"
#include "sr_audio/types.hpp"

#include <cmath>
#include <cstring>
#include <vector>

#include <ksmedia.h>
#include <objbase.h>

namespace sr::audio::rt {

namespace {

enum class ProbeVerdict : uint8_t {
    Unknown = 0,
    Passed  = 1,
    Failed  = 2,
};

struct EndpointProbeEntry {
    uint64_t     endpoint_hash = 0u;
    ProbeVerdict verdict       = ProbeVerdict::Unknown;
};

SRWLOCK                         g_probe_lock = SRWLOCK_INIT;
std::vector<EndpointProbeEntry> g_probe_cache;

uint64_t HashEndpointView(std::wstring_view sv) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : sv) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c + (L'a' - L'A'));
        }
        h ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
        h *= 1099511628211ULL;
    }
    return h;
}

ProbeVerdict LookupProbeCache(uint64_t hash) noexcept {
    AcquireSRWLockShared(&g_probe_lock);
    ProbeVerdict verdict = ProbeVerdict::Unknown;
    for (const auto& e : g_probe_cache) {
        if (e.endpoint_hash == hash) {
            verdict = e.verdict;
            break;
        }
    }
    ReleaseSRWLockShared(&g_probe_lock);
    return verdict;
}

void StoreProbeCache(uint64_t hash, ProbeVerdict verdict) noexcept {
    AcquireSRWLockExclusive(&g_probe_lock);
    for (auto& e : g_probe_cache) {
        if (e.endpoint_hash == hash) {
            e.verdict = verdict;
            ReleaseSRWLockExclusive(&g_probe_lock);
            return;
        }
    }
    if (g_probe_cache.size() >= 128u) {
        g_probe_cache.erase(g_probe_cache.begin());
    }
    g_probe_cache.push_back(EndpointProbeEntry{hash, verdict});
    ReleaseSRWLockExclusive(&g_probe_lock);
}

bool InspectWaveFormat(
    const WAVEFORMATEX* fmt,
    uint32_t&           out_sr,
    uint16_t&           out_ch,
    uint16_t&           out_bits,
    bool&               out_is_float32,
    bool&               out_is_pcm16) noexcept {
    if (!fmt || fmt->nSamplesPerSec < 8000u || fmt->nSamplesPerSec > 192000u ||
        fmt->nBlockAlign != fmt->nChannels * (fmt->wBitsPerSample / 8u)) {
        return false;
    }

    bool is_f32 = false;
    bool is_i16 = false;

    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32u) {
        is_f32 = true;
    } else if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16u) {
        is_i16 = true;
    } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && fmt->cbSize >= 22u) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && fmt->wBitsPerSample == 32u) {
            is_f32 = true;
        } else if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && fmt->wBitsPerSample == 16u) {
            is_i16 = true;
        }
    }

    const uint16_t ch = fmt->nChannels;
    if ((ch == 1u || ch == 2u) && (is_f32 || is_i16)) {
        out_sr         = fmt->nSamplesPerSec;
        out_ch         = ch;
        out_bits       = fmt->wBitsPerSample;
        out_is_float32 = is_f32;
        out_is_pcm16   = is_i16;
        return true;
    }
    if ((ch == 4u || ch == 6u || ch == 8u) && is_f32) {
        out_sr         = fmt->nSamplesPerSec;
        out_ch         = ch;
        out_bits       = fmt->wBitsPerSample;
        out_is_float32 = true;
        out_is_pcm16   = false;
        return true;
    }
    return false;
}

WAVEFORMATEX* AllocStereoFloat48k() noexcept {
    auto* wf = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(sizeof(WAVEFORMATEX)));
    if (!wf) {
        return nullptr;
    }
    std::memset(wf, 0, sizeof(WAVEFORMATEX));
    wf->wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    wf->nChannels       = 2u;
    wf->nSamplesPerSec  = 48000u;
    wf->wBitsPerSample  = 32u;
    wf->nBlockAlign     = 8u;
    wf->nAvgBytesPerSec = 48000u * 8u;
    wf->cbSize          = 0u;
    return wf;
}

uint32_t SnapPeriodFrames(
    uint32_t target_ms,
    uint32_t sample_rate_hz,
    uint32_t fundamental,
    uint32_t min_frames,
    uint32_t max_frames) noexcept {
    if (fundamental == 0u) {
        fundamental = 1u;
    }
    const double raw = (static_cast<double>(sample_rate_hz) * static_cast<double>(target_ms)) * 0.001;
    uint32_t frames  = static_cast<uint32_t>(std::ceil(raw));
    if (frames < min_frames) {
        frames = min_frames;
    }
    const uint32_t rem = frames % fundamental;
    if (rem != 0u) {
        frames += (fundamental - rem);
    }
    if (frames > max_frames) {
        frames = max_frames;
    }
    if (frames < min_frames) {
        frames = min_frames;
    }
    return frames;
}

} // namespace

HRESULT NegotiateRenderFormat(IAudioClient* client, NegotiatedRenderFormat& out_fmt) noexcept {
    if (!client) {
        return E_INVALIDARG;
    }
    out_fmt.wave_format.Reset();

    WAVEFORMATEX* mix = nullptr;
    HRESULT hr        = client->GetMixFormat(&mix);
    if (SUCCEEDED(hr) && mix) {
        if (InspectWaveFormat(mix, out_fmt.sample_rate_hz, out_fmt.channels,
                              out_fmt.bits_per_sample, out_fmt.is_float32, out_fmt.is_pcm16)) {
            out_fmt.wave_format.Reset(mix);
            return S_OK;
        }
        CoTaskMemFree(mix);
        mix = nullptr;
    }

    // Fallback: ask WASAPI for stereo Float32 48 kHz or closest supported shared-mode format
    WAVEFORMATEX* preferred = AllocStereoFloat48k();
    if (!preferred) {
        return E_OUTOFMEMORY;
    }
    WAVEFORMATEX* closest = nullptr;
    hr                    = client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, preferred, &closest);
    if (hr == S_OK) {
        if (closest) {
            CoTaskMemFree(closest);
        }
        out_fmt.wave_format.Reset(preferred);
        out_fmt.sample_rate_hz  = 48000u;
        out_fmt.channels        = 2u;
        out_fmt.bits_per_sample = 32u;
        out_fmt.is_float32      = true;
        out_fmt.is_pcm16        = false;
        return S_OK;
    }
    CoTaskMemFree(preferred);

    if (hr == S_FALSE && closest) {
        if (InspectWaveFormat(closest, out_fmt.sample_rate_hz, out_fmt.channels,
                              out_fmt.bits_per_sample, out_fmt.is_float32, out_fmt.is_pcm16)) {
            out_fmt.wave_format.Reset(closest);
            return S_OK;
        }
        CoTaskMemFree(closest);
    }

    return AUDCLNT_E_UNSUPPORTED_FORMAT;
}

bool VerifyShortPeriodLoopback(
    IAudioClient*     client,
    std::wstring_view endpoint_id,
    uint32_t          period_frames,
    uint32_t          default_period_frames) noexcept {
    if (!client || period_frames == 0u) {
        return false;
    }

    const uint64_t hash = HashEndpointView(endpoint_id);
    if (period_frames >= default_period_frames) {
        return true;
    }

    const ProbeVerdict cached = LookupProbeCache(hash);
    if (cached == ProbeVerdict::Passed) {
        return true;
    }
    if (cached == ProbeVerdict::Failed) {
        return false;
    }

    // Verify buffer size, current padding, and stream latency are coherent without raising errors
    UINT32 buffer_frames = 0u;
    UINT32 padding       = 0u;
    REFERENCE_TIME lat   = 0;

    const bool ok = SUCCEEDED(client->GetBufferSize(&buffer_frames)) &&
                    buffer_frames >= period_frames &&
                    SUCCEEDED(client->GetCurrentPadding(&padding)) &&
                    padding <= buffer_frames &&
                    SUCCEEDED(client->GetStreamLatency(&lat));

    StoreProbeCache(hash, ok ? ProbeVerdict::Passed : ProbeVerdict::Failed);
    return ok;
}

SharedRenderInitResult InitializeSharedRenderClient(
    IAudioClient*       client,
    std::wstring_view   endpoint_id,
    const WAVEFORMATEX* fmt,
    HANDLE              render_event) noexcept {
    SharedRenderInitResult result{};
    if (!client || !fmt) {
        result.hr = E_INVALIDARG;
        return result;
    }

    const DWORD stream_flags = (render_event != nullptr) ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0u;
    const uint64_t ep_hash   = HashEndpointView(endpoint_id);
    const bool allow_short   = (LookupProbeCache(ep_hash) != ProbeVerdict::Failed);

    RtComPtr<IAudioClient3> client3;
    if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient3), client3.PutVoid())) && client3) {
        UINT32 default_frames     = 0u;
        UINT32 fundamental_frames = 0u;
        UINT32 min_frames         = 0u;
        UINT32 max_frames         = 0u;

        if (SUCCEEDED(client3->GetSharedModeEnginePeriod(
                fmt, &default_frames, &fundamental_frames, &min_frames, &max_frames)) &&
            default_frames > 0u) {
            result.default_period_frames = default_frames;

            uint32_t candidates[3]{};
            uint32_t cand_count = 0u;

            auto push_unique = [&](uint32_t frames) noexcept {
                for (uint32_t k = 0; k < cand_count; ++k) {
                    if (candidates[k] == frames) {
                        return;
                    }
                }
                if (cand_count < 3u) {
                    candidates[cand_count++] = frames;
                }
            };

            if (allow_short) {
                push_unique(SnapPeriodFrames(3u, fmt->nSamplesPerSec, fundamental_frames, min_frames, max_frames));
                push_unique(SnapPeriodFrames(5u, fmt->nSamplesPerSec, fundamental_frames, min_frames, max_frames));
            }
            push_unique(default_frames);

            for (uint32_t c = 0; c < cand_count; ++c) {
                const uint32_t period = candidates[c];
                HRESULT hr            = client3->InitializeSharedAudioStream(stream_flags, period, fmt, nullptr);
                if (SUCCEEDED(hr)) {
                    if (render_event != nullptr) {
                        hr = client->SetEventHandle(render_event);
                        if (FAILED(hr)) {
                            result.hr = hr;
                            result.retry_without_event = true;
                            return result;
                        }
                    }
                    if (SUCCEEDED(hr)) {
                        UINT32 buf_frames = 0u;
                        hr = client->GetBufferSize(&buf_frames);
                        if (SUCCEEDED(hr) && buf_frames > 0u) {
                            const bool short_ok = VerifyShortPeriodLoopback(client, endpoint_id, period, default_frames);
                            if (!short_ok) {
                                // ProbeVerdict::Failed is now cached for this endpoint; request caller
                                // to re-open a fresh IAudioClient so it initializes cleanly at default_frames.
                                result.hr                    = E_FAIL;
                                result.short_period_degraded = true;
                                result.retry_default_period  = true;
                                return result;
                            }
                            result.hr                    = S_OK;
                            result.buffer_frames         = buf_frames;
                            result.period_frames         = period;
                            result.used_audio_client3    = true;
                            result.used_event_callback   = (render_event != nullptr);
                            result.short_period_degraded = (period >= default_frames && allow_short && min_frames < default_frames);

                            REFERENCE_TIME lat_hns = 0;
                            double lat_ms          = (static_cast<double>(buf_frames) * 1000.0) / static_cast<double>(fmt->nSamplesPerSec);
                            if (SUCCEEDED(client->GetStreamLatency(&lat_hns)) && lat_hns > 0) {
                                lat_ms += static_cast<double>(lat_hns) * 0.0001;
                            }
                            result.latency_ms = lat_ms;
                            return result;
                        }
                        result.hr = FAILED(hr) ? hr : E_FAIL;
                        return result;
                    }
                }
                if (hr == AUDCLNT_E_ALREADY_INITIALIZED) {
                    result.hr = hr;
                    return result;
                }
            }
        }
    }

    // Fallback to classic IAudioClient::Initialize (20 ms shared buffer)
    constexpr REFERENCE_TIME kFallbackBufferHns = 200000; // 20 ms
    HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, stream_flags, kFallbackBufferHns, 0, fmt, nullptr);
    if (FAILED(hr) && render_event != nullptr) {
        // Retry without event callback (polling render fallback)
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0u, kFallbackBufferHns, 0, fmt, nullptr);
        if (SUCCEEDED(hr)) {
            result.used_event_callback = false;
        }
    } else if (SUCCEEDED(hr)) {
        if (render_event != nullptr) {
            hr = client->SetEventHandle(render_event);
            result.retry_without_event = FAILED(hr);
        }
        result.used_event_callback = (render_event != nullptr) && SUCCEEDED(hr);
    }

    result.hr                    = hr;
    result.short_period_degraded = true;
    if (SUCCEEDED(hr)) {
        UINT32 buf_frames = 0u;
        hr = client->GetBufferSize(&buf_frames);
        if (FAILED(hr) || !buf_frames) {
            result.hr = FAILED(hr) ? hr : E_FAIL;
            return result;
        }
        result.buffer_frames = buf_frames;
        REFERENCE_TIME def_hns = 0;
        REFERENCE_TIME min_hns = 0;
        if (SUCCEEDED(client->GetDevicePeriod(&def_hns, &min_hns)) && def_hns > 0) {
            result.period_frames = static_cast<uint32_t>((static_cast<double>(def_hns) * 1.0e-7) *
                                                         static_cast<double>(fmt->nSamplesPerSec) + 0.5);
            result.default_period_frames = result.period_frames;
        } else {
            result.period_frames         = (buf_frames > 1u) ? (buf_frames / 2u) : 1u;
            result.default_period_frames = result.period_frames;
        }
        REFERENCE_TIME lat_hns = 0;
        double lat_ms = (result.buffer_frames > 0u)
                            ? (static_cast<double>(result.buffer_frames) * 1000.0) / static_cast<double>(fmt->nSamplesPerSec)
                            : 20.0;
        if (SUCCEEDED(client->GetStreamLatency(&lat_hns)) && lat_hns > 0) {
            lat_ms += static_cast<double>(lat_hns) * 0.0001;
        }
        result.latency_ms = lat_ms;
    }
    return result;
}

void InvalidateEndpointProbeCache(std::wstring_view endpoint_id) noexcept {
    const uint64_t hash = HashEndpointView(endpoint_id);
    AcquireSRWLockExclusive(&g_probe_lock);
    for (size_t i = 0; i < g_probe_cache.size(); ++i) {
        if (g_probe_cache[i].endpoint_hash == hash) {
            g_probe_cache[i] = g_probe_cache.back();
            g_probe_cache.pop_back();
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_probe_lock);
}

void ClearAllEndpointProbeCache() noexcept {
    AcquireSRWLockExclusive(&g_probe_lock);
    g_probe_cache.clear();
    ReleaseSRWLockExclusive(&g_probe_lock);
}

} // namespace sr::audio::rt
