#include "internal/rt_assert.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <malloc.h>
#include <new>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace sr::test {

namespace {

std::atomic<uint64_t> g_rt_alloc_violations{0u};
std::atomic<bool>     g_rt_alloc_log_enabled{true};

void RecordRtAllocViolation() noexcept {
    g_rt_alloc_violations.fetch_add(1u, std::memory_order_acq_rel);
    if (g_rt_alloc_log_enabled.load(std::memory_order_acquire)) {
        static constexpr char kMsg[] = "[RT-ALLOC-TRAP] Heap allocation detected inside ScopedRtHotPath!\n";
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        if (err && err != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(err, kMsg, static_cast<DWORD>(sizeof(kMsg) - 1u), &written, nullptr);
        }
    }
}

void* AllocUnaligned(size_t size) noexcept {
    if (::sr::audio::detail::IsRtAudioHotPath()) {
        RecordRtAllocViolation();
    }
    const size_t n = (size == 0u) ? 1u : size;
    return std::malloc(n);
}

void* AllocAligned(size_t size, size_t alignment) noexcept {
    if (::sr::audio::detail::IsRtAudioHotPath()) {
        RecordRtAllocViolation();
    }
    const size_t align = (alignment < sizeof(void*)) ? sizeof(void*) : alignment;
    const size_t n     = (size == 0u) ? align : size;
    return _aligned_malloc(n, align);
}

} // namespace

void ResetRtAllocViolations() noexcept {
    g_rt_alloc_violations.store(0u, std::memory_order_release);
}

uint64_t GetRtAllocViolations() noexcept {
    return g_rt_alloc_violations.load(std::memory_order_acquire);
}

void SetRtAllocTrapLogging(bool enabled) noexcept {
    g_rt_alloc_log_enabled.store(enabled, std::memory_order_release);
}

} // namespace sr::test

// Global C++20 replaceable allocation/deallocation overrides (linked ONLY into sr_tests)

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 28251) // Inconsistent SAL annotation on replaceable global operator new
#endif

void* operator new(size_t size) {
    void* p = ::sr::test::AllocUnaligned(size);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new(size_t size, const std::nothrow_t&) noexcept {
    return ::sr::test::AllocUnaligned(size);
}

void* operator new[](size_t size) {
    void* p = ::sr::test::AllocUnaligned(size);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new[](size_t size, const std::nothrow_t&) noexcept {
    return ::sr::test::AllocUnaligned(size);
}

void* operator new(size_t size, std::align_val_t alignment) {
    void* p = ::sr::test::AllocAligned(size, static_cast<size_t>(alignment));
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new(size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return ::sr::test::AllocAligned(size, static_cast<size_t>(alignment));
}

void* operator new[](size_t size, std::align_val_t alignment) {
    void* p = ::sr::test::AllocAligned(size, static_cast<size_t>(alignment));
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new[](size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return ::sr::test::AllocAligned(size, static_cast<size_t>(alignment));
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, size_t) noexcept {
    std::free(p);
}

void operator delete(void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

void operator delete[](void* p) noexcept {
    std::free(p);
}

void operator delete[](void* p, size_t) noexcept {
    std::free(p);
}

void operator delete[](void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

void operator delete(void* p, std::align_val_t) noexcept {
    _aligned_free(p);
}

void operator delete(void* p, size_t, std::align_val_t) noexcept {
    _aligned_free(p);
}

void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    _aligned_free(p);
}

void operator delete[](void* p, std::align_val_t) noexcept {
    _aligned_free(p);
}

void operator delete[](void* p, size_t, std::align_val_t) noexcept {
    _aligned_free(p);
}

void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    _aligned_free(p);
}

#ifdef _MSC_VER
#pragma warning(pop)
#endif
