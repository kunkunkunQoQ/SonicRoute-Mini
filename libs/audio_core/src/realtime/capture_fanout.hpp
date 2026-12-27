#pragma once

#include "rt_packet_pool.hpp"
#include "sr_audio/dsp.hpp"

#include <atomic>
#include <cstdint>
#include <windows.h>

namespace sr::audio::rt {

inline constexpr uint32_t kMaxSinksPerCapture = 16u;
inline constexpr uint32_t kPacketReserve = 2u * kMaxSinksPerCapture;
static_assert(kPacketReserve < kPacketPoolSlots);

// Different sinks can stall at different times and pin disjoint batches. Once
// in the reserve, allow only one queued packet per sink (plus one being read).
// This preserves the normal burst capacity without allocating a pool per sink.
class SinkPacketRing : public dsp::SpscRing<RtPacketDesc, kPacketPoolSlots / 2u> {
public:
    bool Enqueue(RtPacketPool& pool, const RtPacketDesc& packet, bool in_reserve) noexcept {
        if (in_reserve && !Empty()) return false;
        pool.Retain(packet.slot_index);
        if (TryPush(packet)) return true;
        pool.Release(packet.slot_index);
        return false;
    }
private:
    using SpscRing::TryPush;
};

// One capture thread, writers serialized by the mirror control lock. Only access
// sink pointers inside the read scope. No wait, allocation or lock on capture.
template <class Table>
class CaptureFanout {
public:
    class ReadScope {
    public:
        explicit ReadScope(CaptureFanout& owner) noexcept : owner_(owner) {
            entry_epoch_ = owner_.epoch_.fetch_add(1u, std::memory_order_seq_cst); // odd before selecting the table
            index_       = owner_.active_.load(std::memory_order_seq_cst);
        }
        ~ReadScope() noexcept {
            // Single capture reader: plain release store (mov on x64) avoids a second lock xadd per packet.
            owner_.epoch_.store(entry_epoch_ + 2u, std::memory_order_release);
        }
        ReadScope(const ReadScope&) = delete;
        ReadScope& operator=(const ReadScope&) = delete;
        const Table& Get() const noexcept { return owner_.tables_[index_]; }
    private:
        CaptureFanout& owner_;
        uint64_t       entry_epoch_;
        uint32_t       index_;
    };

    [[nodiscard]] ReadScope Read() noexcept { return ReadScope(*this); }

    void Publish(const Table& table) noexcept {
        SR_ASSERT_NOT_RT_THREAD();
        const auto next = active_.load(std::memory_order_relaxed) ^ 1u;
        tables_[next] = table;
        active_.store(next, std::memory_order_seq_cst);
        // Sequential consistency orders publication against entry: a reader using
        // the old table either finished already or is inside this exact odd epoch.
        // Later readers use the new table. No timeout permits early deletion.
        const auto observed = epoch_.load(std::memory_order_seq_cst);
        if (observed & 1u) {
            uint32_t spins = 0u;
            while (epoch_.load(std::memory_order_acquire) == observed) {
                if (spins < 256u) {
                    YieldProcessor();
                } else if (spins < 272u) {
                    ::SwitchToThread();
                } else {
                    ::Sleep(1);
                }
                ++spins;
            }
        }
    }

private:
    alignas(64) Table                 tables_[2]{};
    alignas(64) std::atomic<uint32_t> active_{0u};
    alignas(64) std::atomic<uint64_t> epoch_{0u};
};

} // namespace sr::audio::rt
