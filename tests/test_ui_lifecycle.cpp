#include "sr_test_kit.hpp"
#include "shell/tray_host_window.hpp"
#include "views/device_targets.hpp"

namespace {

SR_TEST(UiLifecycle, RemapInvalidatesDevicePressButVolumeChangeDoesNot) {
    sr::audio::AudioSnapshot before, after;
    before.render_endpoints.resize(2);
    before.render_endpoints[0].id = L"speaker";
    before.render_endpoints[1].id = L"headset";
    after.render_endpoints = before.render_endpoints;
    after.render_endpoints[0].volume_scalar = 0.42f;
    SR_EXPECT_FALSE(sr::ui::RenderTargetsChanged(&before, &after));
    std::swap(after.render_endpoints[0], after.render_endpoints[1]);
    SR_EXPECT_TRUE(sr::ui::RenderTargetsChanged(&before, &after));
    after.render_endpoints = before.render_endpoints;
    after.default_render_id = L"headset";
    SR_EXPECT_TRUE(sr::ui::RenderTargetsChanged(&before, &after));
    after.render_endpoints.pop_back();
    SR_EXPECT_TRUE(sr::ui::RenderTargetsChanged(&before, &after));
}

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
