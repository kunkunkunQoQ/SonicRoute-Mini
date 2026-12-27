#pragma once

#include "sr_platform/win_raii.hpp"

#include <cstdint>
#include <memory>

namespace sr::ui {

class GpuContext;
class IconAtlas;

enum class GpuState : uint8_t {
    Dormant     = 0,
    WarmVisible = 1,
    CooldownA   = 2, // 0..3s: panels hidden, metering & endpoint watch off, surfaces still warm
    CooldownB   = 3, // 3..20s: PanelSurfaces released + Trim(), waiting for full teardown
    Reclaimed   = 4, // Transient state during full teardown -> transitions to Dormant
};

[[nodiscard]] const char* GpuStateToString(GpuState state) noexcept;

struct GpuLifecycleHooks {
    void (*on_arm_timer)(void* ctx, uint32_t delay_ms)     = nullptr;
    void (*on_kill_timer)(void* ctx)                       = nullptr;
    void (*on_set_engine_active)(void* ctx, bool active)   = nullptr;
    void (*on_release_surfaces)(void* ctx)                 = nullptr;
    void (*on_destroy_windows)(void* ctx)                  = nullptr;
    void (*on_device_recreated)(void* ctx)                 = nullptr;
};

// 4-state GPU & VRAM lifecycle FSM.
// Cold-start safe: starts in Dormant with ZERO graphics objects allocated or DLLs touched.
class GpuLifecycleController {
public:
    GpuLifecycleController() noexcept;
    ~GpuLifecycleController() noexcept;

    GpuLifecycleController(const GpuLifecycleController&) = delete;
    GpuLifecycleController& operator=(const GpuLifecycleController&) = delete;

    void Configure(HWND notify_hwnd, UINT icon_ready_msg, const GpuLifecycleHooks& hooks, void* ctx) noexcept;

    // Transitions to WarmVisible, lazily creating GpuContext + IconAtlas if Dormant.
    [[nodiscard]] bool EnsureWarm() noexcept;

    // Called at T+0s when the last visible panel/popup hides.
    void OnAllPanelsHidden() noexcept;

    // Called when the host one-shot cooldown timer fires (T+3s -> CooldownB, T+20s -> Reclaimed/Dormant).
    void OnCooldownTimerFired() noexcept;

    // Immediate full reclamation (also invoked on shutdown).
    void ReclaimAllNow() noexcept;

    // DeviceLost recovery: 2 HW retries within 5s window -> WARP fallback.
    [[nodiscard]] bool HandleDeviceLost() noexcept;

    // Allows HW rendering to be re-probed after display topology change / power resume.
    void ResetWarpFallback() noexcept;

    [[nodiscard]] GpuState State() const noexcept { return state_; }
    [[nodiscard]] GpuContext* Gpu() noexcept { return gpu_.get(); }
    [[nodiscard]] IconAtlas* Icons() noexcept { return icons_.get(); }
    [[nodiscard]] bool IsUsingWarp() const noexcept { return force_warp_; }

private:
    HWND                        notify_hwnd_           = nullptr;
    UINT                        icon_ready_msg_        = 0;
    GpuLifecycleHooks           hooks_{};
    void*                       hook_ctx_              = nullptr;

    GpuState                    state_                 = GpuState::Dormant;
    bool                        force_warp_            = false;
    uint32_t                    device_lost_count_     = 0;
    ULONGLONG                   device_lost_window_ts_ = 0;

    std::unique_ptr<GpuContext> gpu_;
    std::unique_ptr<IconAtlas>  icons_;
};

} // namespace sr::ui
