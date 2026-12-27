#include "gfx/gpu_lifecycle.hpp"

#include "gfx/gpu_context.hpp"
#include "gfx/icon_atlas.hpp"
#include "sr_platform/ring_log.hpp"

#include <new>

namespace sr::ui {

namespace {

constexpr uint32_t  kCooldownAMs         = 3000u;
constexpr uint32_t  kCooldownBMs         = 17000u;
constexpr ULONGLONG kDeviceLostWindowMs  = 5000ULL;
constexpr uint32_t  kMaxHwRetriesBeforeWarp = 2u;

} // namespace

const char* GpuStateToString(GpuState state) noexcept {
    switch (state) {
    case GpuState::Dormant:     return "Dormant";
    case GpuState::WarmVisible: return "WarmVisible";
    case GpuState::CooldownA:   return "CooldownA";
    case GpuState::CooldownB:   return "CooldownB";
    case GpuState::Reclaimed:   return "Reclaimed";
    }
    return "Dormant";
}

GpuLifecycleController::GpuLifecycleController() noexcept = default;
GpuLifecycleController::~GpuLifecycleController() noexcept {
    ReclaimAllNow();
}

void GpuLifecycleController::Configure(
    HWND                     notify_hwnd,
    UINT                     icon_ready_msg,
    const GpuLifecycleHooks& hooks,
    void*                    ctx) noexcept {
    notify_hwnd_    = notify_hwnd;
    icon_ready_msg_ = icon_ready_msg;
    hooks_          = hooks;
    hook_ctx_       = ctx;
}

bool GpuLifecycleController::EnsureWarm() noexcept {
    if (hooks_.on_kill_timer) {
        hooks_.on_kill_timer(hook_ctx_);
    }

    if (gpu_ && gpu_->IsReady()) {
        // Detect silent GPU TDR / driver update that happened while in CooldownA/B.
        auto* d3d = gpu_->D3dDevice();
        if (d3d != nullptr && FAILED(d3d->GetDeviceRemovedReason())) {
            sr::platform::LogFmt(
                sr::platform::LogLevel::Warn,
                "gpu",
                "EnsureWarm detected removed D3D device (reason=0x%08lX); recreating",
                static_cast<unsigned long>(d3d->GetDeviceRemovedReason()));
            if (hooks_.on_release_surfaces) {
                hooks_.on_release_surfaces(hook_ctx_);
            }
            if (icons_) {
                icons_->Shutdown();
                icons_.reset();
            }
            gpu_->Shutdown();
            gpu_.reset();
        }
    }

    if (!gpu_ || !gpu_->IsReady()) {
        gpu_.reset(new (std::nothrow) GpuContext());
        if (!gpu_ || !gpu_->Initialize(force_warp_)) {
            gpu_.reset();
            state_ = GpuState::Dormant;
            return false;
        }
        icons_.reset(new (std::nothrow) IconAtlas());
        if (icons_) {
            (void)icons_->Initialize(gpu_->D2dDevice(), notify_hwnd_, icon_ready_msg_);
        }
    }

    state_ = GpuState::WarmVisible;
    if (hooks_.on_set_engine_active) {
        hooks_.on_set_engine_active(hook_ctx_, true);
    }
    return true;
}

void GpuLifecycleController::OnAllPanelsHidden() noexcept {
    if (state_ != GpuState::WarmVisible) {
        return;
    }

    state_ = GpuState::CooldownA;
    if (hooks_.on_set_engine_active) {
        hooks_.on_set_engine_active(hook_ctx_, false);
    }
    if (hooks_.on_arm_timer) {
        hooks_.on_arm_timer(hook_ctx_, kCooldownAMs);
    }
    sr::platform::Log(sr::platform::LogLevel::Debug, "gpu", "State -> CooldownA (3s)");
}

void GpuLifecycleController::OnCooldownTimerFired() noexcept {
    if (state_ == GpuState::CooldownA) {
        state_ = GpuState::CooldownB;
        if (hooks_.on_release_surfaces) {
            hooks_.on_release_surfaces(hook_ctx_);
        }
        if (gpu_) {
            gpu_->Trim();
        }
        if (hooks_.on_arm_timer) {
            hooks_.on_arm_timer(hook_ctx_, kCooldownBMs);
        }
        sr::platform::Log(sr::platform::LogLevel::Debug, "gpu", "State -> CooldownB (surfaces released + Trim, 17s)");
        return;
    }

    if (state_ == GpuState::CooldownB) {
        sr::platform::Log(sr::platform::LogLevel::Info, "gpu", "State -> Reclaimed -> Dormant (T+20s full VRAM teardown)");
        ReclaimAllNow();
        // After a full dormant reclamation cycle, allow HW rendering to be re-probed on next open
        // so transient driver installs/TDR storms don't permanently latch CPU WARP.
        ResetWarpFallback();
    }
}

void GpuLifecycleController::ResetWarpFallback() noexcept {
    force_warp_            = false;
    device_lost_count_     = 0;
    device_lost_window_ts_ = 0;
}

void GpuLifecycleController::ReclaimAllNow() noexcept {
    if (state_ == GpuState::Dormant && !gpu_ && !icons_) {
        return;
    }
    if (hooks_.on_kill_timer) {
        hooks_.on_kill_timer(hook_ctx_);
    }
    if (hooks_.on_set_engine_active) {
        hooks_.on_set_engine_active(hook_ctx_, false);
    }

    state_ = GpuState::Reclaimed;

    if (hooks_.on_release_surfaces) {
        hooks_.on_release_surfaces(hook_ctx_);
    }
    if (hooks_.on_destroy_windows) {
        hooks_.on_destroy_windows(hook_ctx_);
    }

    if (icons_) {
        icons_->Shutdown();
        icons_.reset();
    }
    if (gpu_) {
        gpu_->Shutdown();
        gpu_.reset();
    }

    state_ = GpuState::Dormant;
}

bool GpuLifecycleController::HandleDeviceLost() noexcept {
    const ULONGLONG now = ::GetTickCount64();
    if (device_lost_window_ts_ == 0 || (now - device_lost_window_ts_) > kDeviceLostWindowMs) {
        device_lost_window_ts_ = now;
        device_lost_count_     = 1;
    } else {
        ++device_lost_count_;
    }

    if (device_lost_count_ > kMaxHwRetriesBeforeWarp) {
        force_warp_ = true;
    }

    sr::platform::LogFmt(
        sr::platform::LogLevel::Warn,
        "gpu",
        "DeviceLost recovery (attempt=%u, force_warp=%d)",
        device_lost_count_,
        force_warp_ ? 1 : 0);

    if (hooks_.on_release_surfaces) {
        hooks_.on_release_surfaces(hook_ctx_);
    }
    if (icons_) {
        icons_->Shutdown();
        icons_.reset();
    }
    if (gpu_) {
        gpu_->Shutdown();
        gpu_.reset();
    }

    gpu_.reset(new (std::nothrow) GpuContext());
    if (!gpu_ || !gpu_->Initialize(force_warp_)) {
        gpu_.reset();
        // Old surfaces are gone. Detach panels and stop metering until the next open.
        ReclaimAllNow();
        return false;
    }

    icons_.reset(new (std::nothrow) IconAtlas());
    if (icons_) {
        (void)icons_->Initialize(gpu_->D2dDevice(), notify_hwnd_, icon_ready_msg_);
    }

    if (hooks_.on_device_recreated) {
        hooks_.on_device_recreated(hook_ctx_);
    }
    return true;
}

} // namespace sr::ui
