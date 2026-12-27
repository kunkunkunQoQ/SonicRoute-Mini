#include "audio_timing.hpp"
#include "rt_param_block.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>

#include <audioclient.h>
#include <avrt.h>

namespace sr::audio::rt {

namespace {

std::atomic<int64_t> g_qpc_freq{0};

} // namespace

int64_t QpcFrequency() noexcept {
    int64_t f = g_qpc_freq.load(std::memory_order_relaxed);
    if (f > 0) {
        return f;
    }
    LARGE_INTEGER li{};
    if (QueryPerformanceFrequency(&li) && li.QuadPart > 0) {
        f = li.QuadPart;
    } else {
        f = 10000000LL;
    }
    g_qpc_freq.store(f, std::memory_order_relaxed);
    return f;
}

int64_t QpcNow() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

double QpcToMs(int64_t delta_qpc) noexcept {
    const int64_t freq = QpcFrequency();
    return (static_cast<double>(delta_qpc) * 1000.0) / static_cast<double>(freq);
}

int64_t MsToQpc(double ms) noexcept {
    const int64_t freq = QpcFrequency();
    return static_cast<int64_t>((ms * static_cast<double>(freq)) * 0.001);
}

ScopedMmcss::ScopedMmcss() noexcept {
    handle_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index_);
    if (!handle_) {
        task_index_ = 0u;
        handle_     = AvSetMmThreadCharacteristicsW(L"Audio", &task_index_);
    }
    if (handle_) {
        AvSetMmThreadPriority(handle_, AVRT_PRIORITY_HIGH);
    }
}

ScopedMmcss::~ScopedMmcss() noexcept {
    if (handle_) {
        AvRevertMmThreadCharacteristics(handle_);
        handle_ = nullptr;
    }
}

void AudioClockReader::Reset(uint32_t settle_ms) noexcept {
    settle_ms_   = settle_ms;
    cached_freq_ = 0u;
    origin_pos_  = 0u;
    last_pos_    = 0u;
    origin_qpc_  = 0;
    has_origin_  = false;
    settled_     = false;
}

bool AudioClockReader::UpdateRaw(
    uint64_t device_pos,
    uint64_t device_freq,
    int64_t  qpc_now_ticks,
    double&  out_elapsed_device_ms,
    double&  out_elapsed_wall_ms) noexcept {
    out_elapsed_device_ms = 0.0;
    out_elapsed_wall_ms   = 0.0;

    if (device_freq == 0u) {
        return false;
    }

    if (!has_origin_) {
        origin_pos_ = device_pos;
        last_pos_   = device_pos;
        origin_qpc_ = qpc_now_ticks;
        has_origin_ = true;
        settled_    = false;
        return false;
    }

    // Backwards-position rebase guard (device reset, clock wrap, or stream restart)
    if (device_pos < last_pos_ || qpc_now_ticks < origin_qpc_) {
        origin_pos_ = device_pos;
        last_pos_   = device_pos;
        origin_qpc_ = qpc_now_ticks;
        settled_    = false;
        ++rebase_count_;
        return false;
    }

    last_pos_ = device_pos;

    const double wall_ms = QpcToMs(qpc_now_ticks - origin_qpc_);
    if (wall_ms < static_cast<double>(settle_ms_)) {
        settled_ = false;
        return false;
    }

    const double dev_ms = (static_cast<double>(device_pos - origin_pos_) * 1000.0) / static_cast<double>(device_freq);
    out_elapsed_device_ms = dev_ms;
    out_elapsed_wall_ms   = wall_ms;
    settled_              = true;
    return true;
}

bool AudioClockReader::UpdateFromClock(
    IAudioClock* clock,
    double&      out_elapsed_device_ms,
    double&      out_elapsed_wall_ms) noexcept {
    if (!clock) {
        return false;
    }

    if (cached_freq_ == 0u) {
        UINT64 freq = 0u;
        if (FAILED(clock->GetFrequency(&freq)) || freq == 0u) {
            return false;
        }
        cached_freq_ = freq;
    }

    UINT64 pos     = 0u;
    UINT64 qpc_100 = 0u;
    if (FAILED(clock->GetPosition(&pos, &qpc_100))) {
        return false;
    }

    // Prefer the driver-synchronized QPC timestamp (100-ns units -> QPC ticks) when provided.
    int64_t qpc_ticks = 0;
    if (qpc_100 > 0u) {
        const uint64_t freq = static_cast<uint64_t>(QpcFrequency());
        const uint64_t secs = qpc_100 / 10000000ULL;
        const uint64_t rem  = qpc_100 % 10000000ULL;
        qpc_ticks = static_cast<int64_t>(secs * freq + (rem * freq) / 10000000ULL);
    } else {
        qpc_ticks = QpcNow();
    }

    return UpdateRaw(pos, cached_freq_, qpc_ticks, out_elapsed_device_ms, out_elapsed_wall_ms);
}

void AudioDriftController::Reset() noexcept {
    filtered_err_ms_ = 0.0;
    has_filter_      = false;
    integral_        = 0.0;
    ratio_           = 1.0;
}

double AudioDriftController::Update(double measured_buffer_ms, double target_buffer_ms, double dt_sec) noexcept {
    if (!(dt_sec > 0.0) || dt_sec > 1.0) {
        dt_sec = 0.01;
    }

    // Positive error -> buffer fuller than target -> consume slightly faster (> 1.0).
    // Low-pass filter error to suppress 100 Hz capture-vs-render beat sawtooth (~10 ms p-p)
    // and apply a +/-1 ms deadband so steady-state pitch remains rock-solid.
    const double raw_err_ms = measured_buffer_ms - target_buffer_ms;
    if (!has_filter_) {
        filtered_err_ms_ = raw_err_ms;
        has_filter_      = true;
    } else {
        const double alpha = dt_sec / (kEmaTauSec + dt_sec);
        filtered_err_ms_ += alpha * (raw_err_ms - filtered_err_ms_);
    }

    double err_ms = 0.0;
    if (filtered_err_ms_ > kDeadbandMs) {
        err_ms = filtered_err_ms_ - kDeadbandMs;
    } else if (filtered_err_ms_ < -kDeadbandMs) {
        err_ms = filtered_err_ms_ + kDeadbandMs;
    }

    const bool fast_mode  = std::fabs(filtered_err_ms_) >= kFastErrorMs;
    const double max_dev  = fast_mode ? kMaxFastDeviation : kMaxNormalDeviation;

    constexpr double kKp = 0.00022; // 0.22% per 10 ms error
    constexpr double kKi = 0.00004; // slow integral trim

    integral_ += err_ms * dt_sec * kKi;
    const double max_i = max_dev * 0.6;
    if (integral_ > max_i) {
        integral_ = max_i;
    } else if (integral_ < -max_i) {
        integral_ = -max_i;
    }

    double desired_dev = (err_ms * kKp) + integral_;
    if (desired_dev > max_dev) {
        desired_dev = max_dev;
    } else if (desired_dev < -max_dev) {
        desired_dev = -max_dev;
    }

    const double desired_ratio = 1.0 + desired_dev;
    const double max_step      = kMaxSlewPerSec * dt_sec;
    const double delta         = desired_ratio - ratio_;

    if (delta > max_step) {
        ratio_ += max_step;
    } else if (delta < -max_step) {
        ratio_ -= max_step;
    } else {
        ratio_ = desired_ratio;
    }

    // Hard final safety clamp
    if (ratio_ > 1.0 + kMaxFastDeviation) {
        ratio_ = 1.0 + kMaxFastDeviation;
    } else if (ratio_ < 1.0 - kMaxFastDeviation) {
        ratio_ = 1.0 - kMaxFastDeviation;
    }
    return ratio_;
}

MirrorSyncCluster::MirrorSyncCluster(uint32_t spread_ms) noexcept
    : spread_ms_(spread_ms > kMaxSpreadMs ? kMaxSpreadMs : spread_ms) {}

void MirrorSyncCluster::SetSpreadMs(uint32_t spread_ms) noexcept {
    AcquireSRWLockExclusive(&lock_);
    spread_ms_ = (spread_ms > kMaxSpreadMs) ? kMaxSpreadMs : spread_ms;
    PublishLeadsLocked();
    ReleaseSRWLockExclusive(&lock_);
}

uint32_t MirrorSyncCluster::SpreadMs() const noexcept {
    AcquireSRWLockShared(&lock_);
    const uint32_t v = spread_ms_;
    ReleaseSRWLockShared(&lock_);
    return v;
}

void MirrorSyncCluster::RegisterSink(uint64_t sink_id, double latency_ms, uint32_t sample_rate_hz,
                                     RtParamBlock* params) noexcept {
    if (latency_ms < 0.0) {
        latency_ms = 0.0;
    }
    if (sample_rate_hz < 8000u) {
        sample_rate_hz = 48000u;
    }

    AcquireSRWLockExclusive(&lock_);
    for (auto& e : entries_) {
        if (e.sink_id == sink_id) {
            e.latency_ms     = latency_ms;
            e.sample_rate_hz = sample_rate_hz;
            e.params         = params;
            PublishLeadsLocked();
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
    }
    entries_.push_back(SinkEntry{sink_id, latency_ms, sample_rate_hz, params});
    PublishLeadsLocked();
    ReleaseSRWLockExclusive(&lock_);
}

void MirrorSyncCluster::UpdateSinkLatency(uint64_t sink_id, double latency_ms) noexcept {
    if (latency_ms < 0.0) {
        latency_ms = 0.0;
    }
    AcquireSRWLockExclusive(&lock_);
    for (auto& e : entries_) {
        if (e.sink_id == sink_id) {
            e.latency_ms = latency_ms;
            PublishLeadsLocked();
            break;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
}

void MirrorSyncCluster::UnregisterSink(uint64_t sink_id) noexcept {
    AcquireSRWLockExclusive(&lock_);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].sink_id == sink_id) {
            entries_[i] = entries_.back();
            entries_.pop_back();
            PublishLeadsLocked();
            break;
        }
    }
    ReleaseSRWLockExclusive(&lock_);
}

uint16_t MirrorSyncCluster::ComputeLeadFrames(uint64_t sink_id) const noexcept {
    AcquireSRWLockShared(&lock_);
    const uint16_t lead = ComputeLeadLocked(sink_id);
    ReleaseSRWLockShared(&lock_);
    return lead;
}

void MirrorSyncCluster::PublishLeadsLocked() noexcept {
    for (const auto& e : entries_) {
        if (e.params) e.params->UpdateLeadFrames(ComputeLeadLocked(e.sink_id));
    }
}

uint16_t MirrorSyncCluster::ComputeLeadLocked(uint64_t sink_id) const noexcept {
    if (entries_.size() <= 1u || spread_ms_ == 0u) {
        return 0u;
    }

    double   min_lat = entries_[0].latency_ms;
    double   max_lat = entries_[0].latency_ms;
    double   self_lat = 0.0;
    uint32_t self_sr  = 48000u;
    bool     found    = false;

    for (const auto& e : entries_) {
        if (e.latency_ms < min_lat) {
            min_lat = e.latency_ms;
        }
        if (e.latency_ms > max_lat) {
            max_lat = e.latency_ms;
        }
        if (e.sink_id == sink_id) {
            self_lat = e.latency_ms;
            self_sr  = e.sample_rate_hz;
            found    = true;
        }
    }
    const double spread = static_cast<double>(spread_ms_);

    if (!found) {
        return 0u;
    }

    const double target_lat = (max_lat - min_lat <= spread) ? max_lat : (min_lat + spread);
    const double extra_ms   = target_lat - self_lat;
    if (extra_ms <= 0.25) {
        return 0u;
    }

    const double frames = (extra_ms * static_cast<double>(self_sr)) * 0.001;
    if (frames >= 32767.0) {
        return 32767u;
    }
    return static_cast<uint16_t>(frames + 0.5);
}

} // namespace sr::audio::rt
