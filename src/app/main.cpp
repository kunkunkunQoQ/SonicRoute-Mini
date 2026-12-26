#include "sr_audio/engine.hpp"
#include "sr_platform/app_paths.hpp"
#include "sr_platform/config_store.hpp"
#include "sr_platform/crash_dump.hpp"
#include "sr_platform/i18n.hpp"
#include "sr_platform/ring_log.hpp"
#include "sr_platform/single_instance.hpp"
#include "sr_platform/win_raii.hpp"
#include "sr_ui/ui_host.hpp"

#include <shellapi.h>

#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifndef SR_MINI_VERSION_STRING
#define SR_MINI_VERSION_STRING "1.0.0"
#endif

namespace {

struct CliOptions {
    bool                       start_minimized = false;
    bool                       show_version    = false;
    bool                       has_control     = false;
    sr::platform::IpcCommandKind control_kind  = sr::platform::IpcCommandKind::Status;
};

void WriteToStdoutUtf8(std::string_view text) noexcept {
    HANDLE h_out = ::GetStdHandle(STD_OUTPUT_HANDLE);
    bool attached_console = false;
    if (h_out == nullptr || h_out == INVALID_HANDLE_VALUE) {
        if (::AttachConsole(ATTACH_PARENT_PROCESS) != FALSE) {
            attached_console = true;
            h_out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        }
    }
    if (h_out != nullptr && h_out != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        (void)::WriteFile(h_out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }
    if (attached_console) {
        ::FreeConsole();
    }
}

bool ParseCli(CliOptions& out) noexcept {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return true;
    }

    bool ok = true;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--minimized" || arg == L"-m") {
            out.start_minimized = true;
        } else if (arg == L"--version" || arg == L"-v") {
            out.show_version = true;
        } else if (arg == L"--control") {
            if (i + 1 >= argc) {
                ok = false;
                break;
            }
            const std::wstring_view verb(argv[++i]);
            out.has_control = true;
            if (verb == L"status") {
                out.control_kind = sr::platform::IpcCommandKind::Status;
            } else if (verb == L"open-panel") {
                out.control_kind = sr::platform::IpcCommandKind::OpenPanel;
            } else if (verb == L"close-panel") {
                out.control_kind = sr::platform::IpcCommandKind::ClosePanel;
            } else if (verb == L"exit") {
                out.control_kind = sr::platform::IpcCommandKind::Exit;
            } else if (verb == L"activate") {
                out.control_kind = sr::platform::IpcCommandKind::ActivatePanel;
            } else {
                ok = false;
            }
        }
    }

    ::LocalFree(argv);
    return ok;
}

} // namespace

int WINAPI wWinMain(
    _In_     HINSTANCE hInstance,
    _In_opt_ HINSTANCE /*hPrevInstance*/,
    _In_     LPWSTR    /*lpCmdLine*/,
    _In_     int       /*nCmdShow*/) {
    // 1. Per-Monitor DPI v2 awareness before creating any window
    (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 2. Parse CLI options
    CliOptions cli{};
    if (!ParseCli(cli)) {
        return 2;
    }

    if (cli.show_version) {
        std::string ver = "SonicRoute Mini ";
        ver += SR_MINI_VERSION_STRING;
        ver += "\r\n";
        WriteToStdoutUtf8(ver);
        return 0;
    }

    // 3. Resolve data & config paths (EnvOverride -> Portable -> LocalAppData)
    sr::platform::AppPaths paths{};
    if (!sr::platform::ResolveAppPaths(paths)) {
        return 3;
    }

    // 4. Handle --control <status|open-panel|close-panel|exit>
    if (cli.has_control) {
        std::string reply_json;
        const bool sent = sr::platform::SendCommandToPrimary(
            paths.data_dir,
            cli.control_kind,
            (cli.control_kind == sr::platform::IpcCommandKind::Status) ? &reply_json : nullptr,
            3000u);
        if (cli.control_kind == sr::platform::IpcCommandKind::Status && sent && !reply_json.empty()) {
            reply_json.append("\r\n");
            WriteToStdoutUtf8(reply_json);
        }
        return sent ? 0 : 1;
    }

    // 5. Data-dir-scoped single instance guard + secondary handoff
    sr::platform::SingleInstanceGuard instance_guard;
    DWORD inst_err = ERROR_SUCCESS;
    if (!instance_guard.TryAcquire(paths.data_dir, &inst_err)) {
        if (inst_err == ERROR_ALREADY_EXISTS) {
            if (!cli.start_minimized) {
                (void)sr::platform::SendCommandToPrimary(
                    paths.data_dir,
                    sr::platform::IpcCommandKind::ActivatePanel,
                    nullptr,
                    3000u);
            }
            return 0;
        }
        return 4;
    }

    // 6. Install cold-start-safe crash dump handler (never loads dbghelp.dll until actual crash)
    const std::wstring wide_version = sr::platform::Utf8ToWide(SR_MINI_VERSION_STRING);
    sr::platform::InstallCrashHandler(paths.crashes_dir.c_str(), wide_version.c_str());

    // 7. Initialize STA COM for Win32 Shell / UI thread
    sr::platform::ScopedComInit com_init(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // 8. Load configuration & apply i18n language
    sr::platform::ConfigStore config_store(paths.config_path, 250u);
    (void)config_store.Load();
    const sr::platform::MiniConfig cfg = config_store.Snapshot();
    (void)sr::platform::SetLanguage(cfg.language);

    sr::platform::LogFmt(
        sr::platform::LogLevel::Info,
        "app",
        "SonicRoute Mini %s starting (minimized=%d)",
        SR_MINI_VERSION_STRING,
        cli.start_minimized ? 1 : 0);

    // 9. Instantiate UiHost before AudioEngine so static event thunks bind safely
    sr::ui::UiHost ui_host;

    sr::audio::EngineConfig eng_cfg{};
    eng_cfg.include_system_sounds  = false;
    eng_cfg.watch_sessions_on_idle = false;
    eng_cfg.sync_cluster_ms        = 45u;
    eng_cfg.on_event               = &sr::ui::UiHost::AudioEventThunk;
    eng_cfg.on_command_result      = &sr::ui::UiHost::AudioCommandThunk;
    eng_cfg.user_ctx               = &ui_host;

    std::unique_ptr<sr::audio::AudioEngine> engine;
    const sr::audio::Status eng_status = sr::audio::AudioEngine::Create(eng_cfg, engine);
    if (eng_status != sr::audio::Status::Ok || !engine) {
        sr::platform::LogFmt(sr::platform::LogLevel::Fatal, "app", "AudioEngine::Create failed (%d)", static_cast<int>(eng_status));
        config_store.Shutdown();
        sr::platform::UninstallCrashHandler();
        return 5;
    }

    // 10. Load saved per-app routes from config into AudioEngine route memory
    if (!cfg.saved_routes.empty()) {
        std::vector<sr::audio::RouteMemoryEntry> routes;
        routes.reserve(cfg.saved_routes.size());
        for (const auto& r : cfg.saved_routes) {
            sr::audio::RouteMemoryEntry e{};
            e.app_identity_key = r.app_identity_key;
            e.flow             = (r.flow == 1u) ? sr::audio::DataFlow::Capture : sr::audio::DataFlow::Render;
            e.endpoint_id      = r.endpoint_id;
            routes.push_back(std::move(e));
        }
        engine->LoadRouteMemory(routes.data(), routes.size());
    }

    // 11. Initialize cold-start-safe UI shell & run zero-idle-CPU message loop
    int exit_code = 0;
    if (ui_host.Initialize(hInstance, *engine, config_store, paths, instance_guard.Names(), cli.start_minimized)) {
        exit_code = ui_host.RunMessageLoop();
    } else {
        exit_code = 6;
    }

    // 12. Deterministic clean shutdown: UI -> AudioEngine -> ConfigStore flush -> Crash handler
    ui_host.Shutdown();
    engine.reset();
    (void)config_store.FlushNow(false);
    config_store.Shutdown();
    sr::platform::UninstallCrashHandler();
    instance_guard.Release();

    return exit_code;
}
