#pragma once

#include "sr_platform/win_raii.hpp"

#include <cstdint>
#include <memory>

namespace sr::audio {
class AudioEngine;
struct CommandResult;
} // namespace sr::audio

namespace sr::platform {
class ConfigStore;
struct AppPaths;
struct InstanceNames;
} // namespace sr::platform

namespace sr::ui {

class UiHost {
public:
    UiHost() noexcept;
    ~UiHost() noexcept;

    UiHost(const UiHost&) = delete;
    UiHost& operator=(const UiHost&) = delete;
    UiHost(UiHost&&) = delete;
    UiHost& operator=(UiHost&&) = delete;

    bool Initialize(
        HINSTANCE                          hinst,
        sr::audio::AudioEngine&            engine,
        sr::platform::ConfigStore&         config,
        const sr::platform::AppPaths&      paths,
        const sr::platform::InstanceNames& instance_names,
        bool                               start_minimized);

    int  RunMessageLoop();
    void Shutdown();

    // Thread-safe static trampolines for AudioEngine::EngineConfig (user_ctx = UiHost*)
    static void AudioEventThunk(
        void*    user_ctx,
        uint32_t event_mask,
        uint64_t generation,
        int32_t  hr_or_detail) noexcept;

    static void AudioCommandThunk(
        void*                           user_ctx,
        const sr::audio::CommandResult& result) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace sr::ui
