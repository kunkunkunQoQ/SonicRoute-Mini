#pragma once

#include <cstdint>

#include <audioclient.h>
#include <windows.h>

#include "shared_audio_buffers.hpp"

namespace sr::audio::rt {

struct ProcessLoopbackSession {
    RtComPtr<IAudioClient>        client;
    RtComPtr<IAudioCaptureClient> capture_client;
    HANDLE                        capture_event  = nullptr; // non-owning; signaled when event_driven == true
    HRESULT                       hr             = E_FAIL;
    uint32_t                      sample_rate_hz = 48000u;
    uint16_t                      channels       = 2u;
    bool                          is_float32     = true;
    bool                          is_pcm16       = false;
    bool                          event_driven   = false;
    uint32_t                      buffer_frames  = 0u;
    uint32_t                      ladder_rung    = 0u;
};

// Returns true on Windows 10 build >= 20348 / Windows 11 with Process Loopback support.
bool IsProcessLoopbackOsSupported() noexcept;

// Activates VAD\Process_Loopback via dynamic mmdevapi.dll!ActivateAudioInterfaceAsync
// and executes the 6-rung initialization ladder (Float32/PCM16, Event 0ms/20ms, Polling 20ms).
// NEVER passes AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM.
ProcessLoopbackSession CreateProcessLoopbackCapture(
    uint32_t target_pid,
    bool     include_tree,
    HANDLE   capture_event,
    HANDLE   cancel_event) noexcept;

} // namespace sr::audio::rt
