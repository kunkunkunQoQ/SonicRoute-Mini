#pragma once

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <malloc.h>
#include <new>
#include <type_traits>

#include "../internal/rt_assert.hpp"

namespace sr::audio::rt {

inline constexpr uint32_t kMaxPacketFrames   = 2048u;
inline constexpr uint32_t kPacketPoolSlots   = 64u;
inline constexpr uint32_t kInvalidPacketSlot = 0xFFFFFFFFu;

inline constexpr uint32_t kPacketFlagSilent  = 1u << 0;

struct alignas(64) RtAudioPacket {
    alignas(32) float samples[kMaxPacketFrames * 2u]{};
    uint32_t              frame_count   = 0u;
    uint32_t              sample_rate   = 0u;
    uint64_t              qpc_timestamp = 0u;
    uint32_t              flags         = 0u;
    std::atomic<uint32_t> ref_count{0u};
};

struct RtPacketDesc {
    uint32_t slot_index    = kInvalidPacketSlot;
    uint32_t frame_count   = 0u;
    uint32_t sample_rate   = 0u;
    uint32_t flags         = 0u;
    uint64_t qpc_timestamp = 0u;
};

static_assert(std::is_trivially_copyable_v<RtPacketDesc>, "RtPacketDesc must be trivially copyable for SpscRing");

// Fixed 64-slot pre-allocated slab with wait-free 64-bit bitmap acquire & atomic refcount release.
// Zero ABA, zero locks, zero heap allocations on RT audio threads.
class RtPacketPool {
public:
    RtPacketPool() noexcept = default;
    ~RtPacketPool() noexcept { Shutdown(); }

    RtPacketPool(const RtPacketPool&) = delete;
    RtPacketPool& operator=(const RtPacketPool&) = delete;

    // Control thread ONLY: allocates the 64-slot 64-byte aligned slab once.
    bool Initialize() noexcept {
        SR_ASSERT_NOT_RT_THREAD();
        if (slots_) {
            return true;
        }
        void* raw = _aligned_malloc(sizeof(RtAudioPacket) * kPacketPoolSlots, 64u);
        if (!raw) {
            return false;
        }
        slots_ = static_cast<RtAudioPacket*>(raw);
        for (uint32_t i = 0; i < kPacketPoolSlots; ++i) {
            ::new (static_cast<void*>(&slots_[i])) RtAudioPacket();
        }
        free_mask_.store(~0ULL, std::memory_order_release);
        return true;
    }

    // Control thread ONLY: must be called after all RT producers/consumers have stopped.
    void Shutdown() noexcept {
        SR_ASSERT_NOT_RT_THREAD();
        if (slots_) {
            for (uint32_t i = 0; i < kPacketPoolSlots; ++i) {
                slots_[i].~RtAudioPacket();
            }
            _aligned_free(slots_);
            slots_ = nullptr;
        }
        free_mask_.store(0ULL, std::memory_order_release);
    }

    bool IsInitialized() const noexcept {
        return slots_ != nullptr;
    }

    // RT-safe: wait-free CAS acquire from 64-bit free bitmap.
    uint32_t Acquire(uint32_t initial_refs = 1u) noexcept {
        if (!slots_ || initial_refs == 0u) {
            return kInvalidPacketSlot;
        }
        uint64_t mask = free_mask_.load(std::memory_order_acquire);
        while (mask != 0ULL) {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(mask));
            const uint64_t bit = 1ULL << idx;
            if (free_mask_.compare_exchange_weak(
                    mask,
                    mask & ~bit,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                slots_[idx].frame_count   = 0u;
                slots_[idx].sample_rate   = 0u;
                slots_[idx].qpc_timestamp = 0u;
                slots_[idx].flags         = 0u;
                slots_[idx].ref_count.store(initial_refs, std::memory_order_release);
                return idx;
            }
        }
        return kInvalidPacketSlot;
    }

    // RT-safe: increments refcount prior to handing slot to an additional consumer.
    void Retain(uint32_t slot_index) noexcept {
        if (slot_index < kPacketPoolSlots && slots_) {
            slots_[slot_index].ref_count.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    // RT-safe: decrements refcount; returns slot to free bitmap on 1 -> 0 transition.
    void Release(uint32_t slot_index) noexcept {
        if (slot_index >= kPacketPoolSlots || !slots_) {
            return;
        }
        if (slots_[slot_index].ref_count.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
            free_mask_.fetch_or(1ULL << slot_index, std::memory_order_release);
        }
    }

    RtAudioPacket* Packet(uint32_t slot_index) noexcept {
        return (slots_ && slot_index < kPacketPoolSlots) ? &slots_[slot_index] : nullptr;
    }

    const RtAudioPacket* Packet(uint32_t slot_index) const noexcept {
        return (slots_ && slot_index < kPacketPoolSlots) ? &slots_[slot_index] : nullptr;
    }

    uint32_t FreeCount() const noexcept {
        return static_cast<uint32_t>(std::popcount(free_mask_.load(std::memory_order_acquire)));
    }

private:
    // Keep read-only slab pointer on its own cache line away from the hotly mutated free_mask_.
    RtAudioPacket*                    slots_ = nullptr;
    alignas(64) std::atomic<uint64_t> free_mask_{0ULL};
};

} // namespace sr::audio::rt
