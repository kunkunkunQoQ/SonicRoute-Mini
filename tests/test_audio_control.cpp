#include "sr_test_kit.hpp"
#include "policy/audio_policy_config.hpp"
#include "sr_audio/engine.hpp"

namespace {
using namespace sr::audio;

// Never call the machine's policy factory to test writes or global resets.
struct FakePolicy final : policy::IAudioPolicyConfigFactory {
    ULONG refs = 1;
    HRESULT read_result = S_OK;
    HRESULT console_result = S_OK;
    unsigned writes = 0;
    ERole last_role = eCommunications;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel*) override { return E_NOTIMPL; }
#define UNUSED_SLOT(n) HRESULT STDMETHODCALLTYPE _Pad##n() override { return E_NOTIMPL; }
    UNUSED_SLOT(06) UNUSED_SLOT(07) UNUSED_SLOT(08) UNUSED_SLOT(09)
    UNUSED_SLOT(10) UNUSED_SLOT(11) UNUSED_SLOT(12) UNUSED_SLOT(13) UNUSED_SLOT(14)
    UNUSED_SLOT(15) UNUSED_SLOT(16) UNUSED_SLOT(17) UNUSED_SLOT(18) UNUSED_SLOT(19)
    UNUSED_SLOT(20) UNUSED_SLOT(21) UNUSED_SLOT(22) UNUSED_SLOT(23) UNUSED_SLOT(24)
#undef UNUSED_SLOT

    HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(UINT32, EDataFlow, ERole role, HSTRING) override {
        ++writes;
        last_role = role;
        return role == eConsole ? console_result : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(UINT32, EDataFlow, ERole, HSTRING* value) override {
        *value = nullptr;
        return read_result;
    }
    HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() override { return E_ACCESSDENIED; }
};

SR_TEST(AudioControl, ReadFailureCannotWriteOrUseDisconnectedFactory) {
    FakePolicy fake;
    policy::AudioPolicyConfig client(&fake);
    fake.read_result = E_ACCESSDENIED;
    SR_EXPECT_EQ(client.SetPersistedEndpoint(123, DataFlow::Render, {}), E_ACCESSDENIED);
    SR_EXPECT_TRUE(client.IsInitialized());
    fake.read_result = RPC_E_DISCONNECTED;
    SR_EXPECT_EQ(client.SetPersistedEndpoint(123, DataFlow::Render, {}), RPC_E_DISCONNECTED);
    SR_EXPECT_FALSE(client.IsInitialized());
    SR_EXPECT_EQ(fake.writes, 0u);
    SR_EXPECT_EQ(fake.refs, 1u);
}

SR_TEST(AudioControl, MissingRouteRollbackAndPartialReset) {
    FakePolicy fake;
    policy::AudioPolicyConfig client(&fake);
    fake.read_result = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    fake.console_result = E_ACCESSDENIED;
    const uint32_t pid = 123;
    SR_EXPECT_EQ(client.SetPersistedEndpoint(pid, DataFlow::Render, {}), E_ACCESSDENIED);
    SR_EXPECT_EQ(fake.writes, 3u);
    SR_EXPECT_EQ(fake.last_role, eMultimedia);
    SR_EXPECT_EQ(client.ResetAllPersistedEndpoints(nullptr, 0), E_ACCESSDENIED);
    fake.console_result = S_OK;
    SR_EXPECT_EQ(client.ResetAllPersistedEndpoints(&pid, 1), S_FALSE);
    SR_EXPECT_EQ(fake.writes, 7u);
}

SR_TEST(AudioControl, DrainOnExitPreservesCommandIdentityAndLastDrag) {
    std::vector<CommandResult> results;
    EngineConfig cfg{};
    cfg.user_ctx = &results;
    cfg.on_command_result = [](void* ctx, const CommandResult& result) noexcept {
        static_cast<std::vector<CommandResult>*>(ctx)->push_back(result);
    };
    std::unique_ptr<AudioEngine> engine;
    SR_REQUIRE_EQ(AudioEngine::Create(cfg, engine), Status::Ok);
    // Empty endpoint and PID 0 take validation paths before any policy/device writes.
    AudioCommand volume{};
    volume.kind = CommandKind::SetEndpointVolume;
    volume.scalar = 0.3f;
    volume.drag_version = 1;
    const auto first = engine->PostCommand(volume);
    volume.drag_version = 2;
    const auto last = engine->PostCommand(volume);
    AudioCommand route{};
    route.kind = CommandKind::SetAppRoute;
    const auto route_id = engine->PostCommand(route);
    engine->DrainAndStop();
    SR_EXPECT_EQ(engine->PostCommand(route), 0ULL);
    SR_REQUIRE_EQ(results.size(), 3u);
    SR_EXPECT_EQ(results.front().cmd_id, first);
    for (const auto& result : results) {
        if (result.cmd_id == route_id) {
            SR_EXPECT_EQ(result.kind, CommandKind::SetAppRoute);
            SR_EXPECT_EQ(result.status, Status::NotRoutable);
        } else {
            SR_EXPECT_EQ(result.kind, CommandKind::SetEndpointVolume);
            SR_EXPECT_EQ(result.status, Status::InvalidArg);
            SR_EXPECT_EQ(result.drag_version, result.cmd_id == last ? 2u : 1u);
        }
    }
}
} // namespace
