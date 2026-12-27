#pragma once

#include <cstdint>
#include <string_view>

#include "sr_audio/types.hpp"
#include "process_loopback.hpp"

namespace sr::audio::rt {

struct MirrorStreamFactory {
    decltype(&CreateProcessLoopbackCapture) capture = nullptr;
    HRESULT (*render)(const std::wstring&, RtComPtr<IAudioClient>&) noexcept = nullptr;
};

// Modular real-time Process Loopback & Multi-Output Forwarding engine.
// Zero threads, zero WASAPI clients, zero slab memory allocated until StartMirror() is called.
class MirrorEngine {
public:
    explicit MirrorEngine(uint32_t sync_cluster_ms = 45, MirrorStreamFactory factory = {}) noexcept;
    ~MirrorEngine() noexcept;

    MirrorEngine(const MirrorEngine&) = delete;
    MirrorEngine& operator=(const MirrorEngine&) = delete;

    Status   StartMirror(const MirrorSpec& spec, uint64_t& out_mirror_id,
                         const AudioSnapshot* initial_snapshot = nullptr) noexcept;
    Status   UpdateMirrorGain(uint64_t mirror_id, float gain, bool muted) noexcept;
    Status   GetMirrorStats(uint64_t mirror_id, MirrorStats& out_stats) const noexcept;
    void     StopMirror(uint64_t mirror_id) noexcept;
    void     StopAll() noexcept;
    uint32_t ActiveMirrorCount() const noexcept;

    void     SetSyncClusterSpreadMs(uint32_t spread_ms) noexcept;
    void     NotifyPowerResume() noexcept;
    void     ReconcileEndpoints(const AudioSnapshot& snapshot, const std::vector<std::wstring>& invalidated) noexcept;

    static bool IsProcessLoopbackSupported() noexcept;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace sr::audio::rt
