#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "types.hpp"

namespace sr::audio {

class AudioEngine {
public:
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;
    ~AudioEngine() noexcept;

    // Factory: initializes single MTA control worker (zero idle timers, zero RT mirror threads)
    static Status Create(const EngineConfig& config, std::unique_ptr<AudioEngine>& out_engine) noexcept;

    // Channel A: Lock-free immutable snapshot access (safe from UI STA thread)
    SnapshotPtr LatestSnapshot() const noexcept;

    // Channel B: Zero-lock, zero-allocation hot peak readout
    float ReadPeak(uint64_t expected_generation, uint32_t peak_slot) const noexcept;
    uint32_t ReadPeaksBatch(uint64_t expected_generation, float* out_peaks, uint32_t cap) const noexcept;
    bool HasActivePeakSignal() const noexcept;

    // Channel C: Non-blocking asynchronous command dispatch (returns monotonic cmd_id, 0 on queue full)
    uint64_t PostCommand(const AudioCommand& cmd) noexcept;

    // Terminal UI shutdown, called outside callbacks. Finish accepted writes before exporting routes.
    void DrainAndStop() noexcept;

    // Visibility-scoped idle CPU gates
    uint64_t SetMeteringActive(bool active, uint32_t interval_ms = 33) noexcept;
    uint64_t SetEndpointWatchActive(bool active) noexcept;
    uint64_t SetForegroundPid(uint32_t pid) noexcept;
    uint64_t NotifyPowerResume() noexcept;
    uint64_t RequestRefresh() noexcept;

    // Route memory persistence bridge (host persists via config.json; engine auto-reapplies on session/device arrival)
    void LoadRouteMemory(const RouteMemoryEntry* entries, size_t count) noexcept;
    void ExportRouteMemory(std::vector<RouteMemoryEntry>& out) const noexcept;

    // Modular Real-Time Process Loopback Multi-Output Forwarding (0 runtime cost until StartMirror is called)
    Status StartMirror(const MirrorSpec& spec, uint64_t& out_mirror_id) noexcept;
    Status UpdateMirrorGain(uint64_t mirror_id, float gain, bool muted) noexcept;
    Status GetMirrorStats(uint64_t mirror_id, MirrorStats& out_stats) const noexcept;
    void   StopMirror(uint64_t mirror_id) noexcept;
    uint32_t ActiveMirrorCount() const noexcept;

    // Diagnostics / capabilities
    static uint32_t QueryFeatureFlags() noexcept;
    static uint32_t QueryOsBuildNumber() noexcept;

private:
    struct Impl;
    explicit AudioEngine(Impl* impl) noexcept;
    Impl* impl_ = nullptr;
};

} // namespace sr::audio
