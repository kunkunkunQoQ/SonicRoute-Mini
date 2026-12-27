#pragma once

#include <cstdint>
#include <vector>

#include <windows.h>

struct IAudioClock;

namespace sr::audio::rt {

int64_t QpcNow() noexcept;
int64_t QpcFrequency() noexcept;
double  QpcToMs(int64_t delta_qpc) noexcept;
int64_t MsToQpc(double ms) noexcept;

// RAII MMCSS registration: "Pro Audio" with automatic fallback to "Audio".
class ScopedMmcss {
public:
    ScopedMmcss() noexcept;
    ~ScopedMmcss() noexcept;

    ScopedMmcss(const ScopedMmcss&) = delete;
    ScopedMmcss& operator=(const ScopedMmcss&) = delete;

    bool IsActive() const noexcept { return handle_ != nullptr; }

private:
    HANDLE handle_     = nullptr;
    DWORD  task_index_ = 0u;
};

// Monotonic WASAPI IAudioClock reader with 40 ms settle ignore and backwards-position rebase guard.
class AudioClockReader {
public:
    static constexpr uint32_t kDefaultSettleMs = 40u;

    AudioClockReader() noexcept = default;

    void Reset(uint32_t settle_ms = kDefaultSettleMs) noexcept;

    // Pure-value update (also directly testable without live COM IAudioClock).
    // Returns true once settled and valid elapsed deltas are populated.
    bool UpdateRaw(
        uint64_t device_pos,
        uint64_t device_freq,
        int64_t  qpc_now_ticks,
        double&  out_elapsed_device_ms,
        double&  out_elapsed_wall_ms) noexcept;

    bool UpdateFromClock(
        IAudioClock* clock,
        double&      out_elapsed_device_ms,
        double&      out_elapsed_wall_ms) noexcept;

    uint32_t RebaseCount() const noexcept { return rebase_count_; }
    bool     IsSettled() const noexcept { return settled_; }

private:
    uint32_t settle_ms_        = kDefaultSettleMs;
    uint64_t cached_freq_      = 0u;
    uint64_t origin_pos_       = 0u;
    uint64_t last_pos_         = 0u;
    int64_t  origin_qpc_       = 0;
    uint32_t rebase_count_     = 0u;
    bool     has_origin_       = false;
    bool     settled_          = false;
};

// Bounded, slew-limited PI drift controller:
//   Normal mode       : ±0.35% ([0.9965, 1.0035])
//   Fast-converge mode: ±0.55% ([0.9945, 1.0055])
class AudioDriftController {
public:
    static constexpr double kMaxNormalDeviation = 0.0035;
    static constexpr double kMaxFastDeviation   = 0.0055;
    static constexpr double kFastErrorMs        = 12.0;
    static constexpr double kMaxSlewPerSec      = 0.05; // 0.0005 per 10 ms
    static constexpr double kDeadbandMs         = 1.0;
    static constexpr double kEmaTauSec          = 0.18; // low-pass attenuates 100 Hz capture/render sawtooth

    AudioDriftController() noexcept = default;

    void   Reset() noexcept;
    double Update(double measured_buffer_ms, double target_buffer_ms, double dt_sec) noexcept;
    double Ratio() const noexcept { return ratio_; }

private:
    double filtered_err_ms_ = 0.0;
    bool   has_filter_      = false;
    double integral_        = 0.0;
    double ratio_           = 1.0;
};

// Multi-output latency alignment cluster (configurable 0..80 ms spread, default 45 ms).
// Control-plane SRWLOCK ONLY (RT threads read computed lead_frames via atomic RtParamBlock).
class RtParamBlock;
class MirrorSyncCluster {
public:
    static constexpr uint32_t kDefaultSpreadMs = 45u;
    static constexpr uint32_t kMaxSpreadMs     = 80u;

    explicit MirrorSyncCluster(uint32_t spread_ms = kDefaultSpreadMs) noexcept;
    ~MirrorSyncCluster() noexcept = default;

    MirrorSyncCluster(const MirrorSyncCluster&) = delete;
    MirrorSyncCluster& operator=(const MirrorSyncCluster&) = delete;

    void     SetSpreadMs(uint32_t spread_ms) noexcept;
    uint32_t SpreadMs() const noexcept;

    // A bound parameter block must stay alive until UnregisterSink returns.
    void     RegisterSink(uint64_t sink_id, double latency_ms, uint32_t sample_rate_hz,
                          RtParamBlock* params = nullptr) noexcept;
    void     UpdateSinkLatency(uint64_t sink_id, double latency_ms) noexcept;
    void     UnregisterSink(uint64_t sink_id) noexcept;
    uint16_t ComputeLeadFrames(uint64_t sink_id) const noexcept;

private:
    struct SinkEntry {
        uint64_t sink_id        = 0u;
        double   latency_ms     = 0.0;
        uint32_t sample_rate_hz = 48000u;
        RtParamBlock* params = nullptr;
    };

    void PublishLeadsLocked() noexcept;
    uint16_t ComputeLeadLocked(uint64_t sink_id) const noexcept;

    mutable SRWLOCK        lock_ = SRWLOCK_INIT;
    uint32_t               spread_ms_ = kDefaultSpreadMs;
    std::vector<SinkEntry> entries_;
};

} // namespace sr::audio::rt
