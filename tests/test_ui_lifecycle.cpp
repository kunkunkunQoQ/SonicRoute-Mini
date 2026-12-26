#include "sr_test_kit.hpp"
#include "shell/tray_host_window.hpp"

namespace {

SR_TEST(UiLifecycle, DestroyDoesNotCallBackIntoRetiredHost) {
    unsigned late_calls = 0;
    {
        sr::ui::TrayHostWindow tray;
        sr::ui::GpuLifecycleHooks hooks{};
        hooks.on_set_engine_active = [](void* ctx, bool) { ++*static_cast<unsigned*>(ctx); };
        hooks.on_kill_timer = [](void* ctx) { ++*static_cast<unsigned*>(ctx); };
        tray.GpuLifecycle().Configure(nullptr, 0, hooks, &late_calls);
        tray.Destroy();
        // wWinMain releases the engine here, before both tray and GPU destructors.
        late_calls = 0;
    }
    SR_EXPECT_EQ(late_calls, 0u);
}

} // namespace
