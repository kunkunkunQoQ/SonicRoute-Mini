#pragma once

#include <cstdint>

namespace sr::audio::detail {

// Exported thread-local state queried by unit-test RT heap allocation trap
bool IsRtAudioHotPath() noexcept;
void SetRtAudioHotPath(bool active) noexcept;

struct ScopedRtHotPath {
    bool prev = false;
    ScopedRtHotPath() noexcept : prev(IsRtAudioHotPath()) {
        SetRtAudioHotPath(true);
    }
    ~ScopedRtHotPath() noexcept {
        SetRtAudioHotPath(prev);
    }
    ScopedRtHotPath(const ScopedRtHotPath&) = delete;
    ScopedRtHotPath& operator=(const ScopedRtHotPath&) = delete;
};

} // namespace sr::audio::detail

#if defined(_DEBUG)
#define SR_ASSERT_NOT_RT_THREAD() do { if (::sr::audio::detail::IsRtAudioHotPath()) { __debugbreak(); } } while (0)
#else
#define SR_ASSERT_NOT_RT_THREAD() ((void)0)
#endif
