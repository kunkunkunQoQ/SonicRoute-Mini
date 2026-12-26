#pragma once

#include "rt_packet_pool.hpp"
#include "sr_audio/dsp.hpp"

#include <atomic>
#include <cstdint>
#include <windows.h>

namespace sr::audio::rt {

// A stalled consumer must not pin every slot in the shared capture pool.
using SinkPacketRing = dsp::SpscRing<RtPacketDesc, kPacketPoolSlots / 2u>;

// One capture thread, writers serialized by the mirror control lock. Only access
// sink pointers inside the read scope. No wait, allocation or lock on capture.
template <class Table>
class CaptureFanout {
public:
    class ReadScope {
    public:
        explicit ReadScope(CaptureFanout& owner) noexcept : owner_(owner) {
            owner_.epoch_.fetch_add(1u); // odd before selecting the table
            index_ = owner_.active_.load();
        }
        ~ReadScope() noexcept { owner_.epoch_.fetch_add(1u); }
        ReadScope(const ReadScope&) = delete;
        ReadScope& operator=(const ReadScope&) = delete;
        const Table& Get() const noexcept { return owner_.tables_[index_]; }
    private:
        CaptureFanout& owner_;
        uint32_t index_;
    };

    [[nodiscard]] ReadScope Read() noexcept { return ReadScope(*this); }

    void Publish(const Table& table) noexcept {
        SR_ASSERT_NOT_RT_THREAD();
        const auto next = active_.load() ^ 1u;
        tables_[next] = table;
        active_.store(next);
        // Sequential consistency orders publication against entry: a reader using
        // the old table either finished already or is inside this exact odd epoch.
        // Later readers use the new table. No timeout permits early deletion.
        const auto observed = epoch_.load();
        if (observed & 1u) {
            while (epoch_.load() == observed) ::Sleep(1);
        }
    }

private:
    Table tables_[2]{};
    std::atomic<uint32_t> active_{0u};
    std::atomic<uint64_t> epoch_{0u};
};

} // namespace sr::audio::rt
