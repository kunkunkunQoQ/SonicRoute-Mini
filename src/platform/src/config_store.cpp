#include "sr_platform/config_store.hpp"

#include "sr_platform/atomic_file.hpp"

#include <algorithm>

namespace sr::platform {

namespace {

int ClampInt(int v, int lo, int hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

bool EqualsWideInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        if (ca != cb) return false;
    }
    return true;
}

std::string_view StripUtf8Bom(std::string_view s) noexcept {
    if (s.size() >= 3 &&
        static_cast<uint8_t>(s[0]) == 0xEFu &&
        static_cast<uint8_t>(s[1]) == 0xBBu &&
        static_cast<uint8_t>(s[2]) == 0xBFu) {
        return s.substr(3);
    }
    return s;
}

enum class ConfigFileState { Loaded, Missing, Unreadable, Corrupt };

ConfigFileState TryLoadConfigFile(std::wstring_view path, MiniConfig& out_cfg) {
    DWORD error = ERROR_SUCCESS;
    std::string raw_utf8;
    if (!ReadFileUtf8(path, raw_utf8, kJsonMaxInputBytes, &error)) {
        return (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            ? ConfigFileState::Missing : ConfigFileState::Unreadable;
    }

    JsonValue root;
    if (!ParseJson(StripUtf8Bom(raw_utf8), root)) {
        return ConfigFileState::Corrupt;
    }
    // A newer Mini owns this schema. Keep its file in place even when a v1 backup exists.
    if (const auto* ver = root.Find("schema_version"); ver && ver->AsDouble() > kMiniConfigSchemaVersion) {
        return ConfigFileState::Unreadable;
    }
    return DeserializeMiniConfig(root, out_cfg) ? ConfigFileState::Loaded : ConfigFileState::Corrupt;
}

} // namespace

void SanitizeMiniConfig(MiniConfig& cfg) {
    cfg.schema_version = kMiniConfigSchemaVersion;

    if (cfg.language != "" && cfg.language != "zh-CN" && cfg.language != "en-US") {
        if (cfg.language.size() >= 2 && (cfg.language[0] == 'z' || cfg.language[0] == 'Z') &&
            (cfg.language[1] == 'h' || cfg.language[1] == 'H')) {
            cfg.language = "zh-CN";
        } else if (cfg.language.size() >= 2 && (cfg.language[0] == 'e' || cfg.language[0] == 'E') &&
                   (cfg.language[1] == 'n' || cfg.language[1] == 'N')) {
            cfg.language = "en-US";
        } else {
            cfg.language.clear();
        }
    }

    cfg.theme_mode            = ClampInt(cfg.theme_mode, 0, 2);
    cfg.accent_preset         = ClampInt(cfg.accent_preset, 0, 4);
    cfg.backdrop_mode         = ClampInt(cfg.backdrop_mode, 0, 2);
    cfg.background_opacity    = ClampInt(cfg.background_opacity, 0, 100);
    cfg.row_style             = ClampInt(cfg.row_style, 0, 1);
    cfg.enable_app_forwarding = true; // Core feature: always enabled
    cfg.panel_height_dip      = ClampInt(cfg.panel_height_dip, 350, 850);
    cfg.pos_mode         = ClampInt(cfg.pos_mode, 0, 1);
    cfg.tray_wheel_mode  = ClampInt(cfg.tray_wheel_mode, 0, 2);
    cfg.volume_step      = ClampInt(cfg.volume_step, 1, 20);

    // Deduplicate hidden_device_ids (case-insensitive) and drop empties
    {
        std::vector<std::wstring> clean;
        clean.reserve(cfg.hidden_device_ids.size());
        for (auto& id : cfg.hidden_device_ids) {
            if (id.empty()) continue;
            bool dup = false;
            for (const auto& existing : clean) {
                if (EqualsWideInsensitive(existing, id)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) clean.push_back(std::move(id));
        }
        cfg.hidden_device_ids = std::move(clean);
    }

    // Deduplicate linked_render_device_ids (case-insensitive), drop empties & capture endpoints ({0.0.1.*)
    {
        std::vector<std::wstring> clean;
        clean.reserve(cfg.linked_render_device_ids.size());
        for (auto& id : cfg.linked_render_device_ids) {
            if (id.empty()) continue;
            if (id.size() >= 7u && EqualsWideInsensitive(std::wstring_view(id).substr(0, 7), L"{0.0.1.")) {
                continue;
            }
            bool dup = false;
            for (const auto& existing : clean) {
                if (EqualsWideInsensitive(existing, id)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) clean.push_back(std::move(id));
        }
        cfg.linked_render_device_ids = std::move(clean);
    }

    // Deduplicate device_aliases (last entry wins), drop empty id or empty alias
    {
        std::vector<MiniConfig::DeviceAlias> clean;
        clean.reserve(cfg.device_aliases.size());
        for (auto& item : cfg.device_aliases) {
            if (item.id.empty() || item.alias.empty()) continue;
            bool updated = false;
            for (auto& existing : clean) {
                if (EqualsWideInsensitive(existing.id, item.id)) {
                    existing.alias = std::move(item.alias);
                    updated = true;
                    break;
                }
            }
            if (!updated) clean.push_back(std::move(item));
        }
        cfg.device_aliases = std::move(clean);
    }

    // Deduplicate saved_routes by (app_identity_key, flow), drop empty key/endpoint
    {
        std::vector<MiniConfig::SavedRoute> clean;
        clean.reserve(cfg.saved_routes.size());
        for (auto& item : cfg.saved_routes) {
            if (item.app_identity_key.empty() || item.endpoint_id.empty()) continue;
            item.flow = item.flow > 1u ? 0u : item.flow;
            bool updated = false;
            for (auto& existing : clean) {
                if (existing.flow == item.flow &&
                    EqualsWideInsensitive(existing.app_identity_key, item.app_identity_key)) {
                    existing.endpoint_id = std::move(item.endpoint_id);
                    updated = true;
                    break;
                }
            }
            if (!updated) clean.push_back(std::move(item));
        }
        cfg.saved_routes = std::move(clean);
    }
}

JsonValue SerializeMiniConfig(const MiniConfig& cfg) {
    JsonValue root = JsonValue::MakeObject();
    root.Set("schema_version",     JsonValue::MakeInt(cfg.schema_version));
    root.Set("language",           JsonValue::MakeString(cfg.language));
    root.Set("theme_mode",         JsonValue::MakeInt(cfg.theme_mode));
    root.Set("accent_preset",      JsonValue::MakeInt(cfg.accent_preset));
    root.Set("backdrop_mode",         JsonValue::MakeInt(cfg.backdrop_mode));
    root.Set("background_opacity",    JsonValue::MakeInt(cfg.background_opacity));
    root.Set("row_style",             JsonValue::MakeInt(cfg.row_style));
    root.Set("show_peak_meter",       JsonValue::MakeBool(cfg.show_peak_meter));
    root.Set("show_input_routing",    JsonValue::MakeBool(cfg.show_input_routing));
    root.Set("enable_app_forwarding", JsonValue::MakeBool(cfg.enable_app_forwarding));
    root.Set("devices_first_open_done", JsonValue::MakeBool(cfg.devices_first_open_done));
    root.Set("device_panel_open",     JsonValue::MakeBool(cfg.device_panel_open));
    root.Set("panel_height_dip",   JsonValue::MakeInt(cfg.panel_height_dip));
    root.Set("pos_mode",           JsonValue::MakeInt(cfg.pos_mode));
    root.Set("custom_x_dip",       JsonValue::MakeInt(cfg.custom_x_dip));
    root.Set("custom_y_dip",       JsonValue::MakeInt(cfg.custom_y_dip));
    root.Set("tray_wheel_mode",    JsonValue::MakeInt(cfg.tray_wheel_mode));
    root.Set("tray_wheel_paused",  JsonValue::MakeBool(cfg.tray_wheel_paused));
    root.Set("volume_step",        JsonValue::MakeInt(cfg.volume_step));
    root.Set("hotkey_mods",        JsonValue::MakeInt(static_cast<int64_t>(cfg.hotkey_mods)));
    root.Set("hotkey_vk",          JsonValue::MakeInt(static_cast<int64_t>(cfg.hotkey_vk)));
    root.Set("launch_on_startup",  JsonValue::MakeBool(cfg.launch_on_startup));

    JsonValue hidden_arr = JsonValue::MakeArray();
    for (const auto& id : cfg.hidden_device_ids) {
        hidden_arr.Push(JsonValue::MakeString(WideToUtf8(id)));
    }
    root.Set("hidden_device_ids", std::move(hidden_arr));

    JsonValue linked_arr = JsonValue::MakeArray();
    for (const auto& id : cfg.linked_render_device_ids) {
        linked_arr.Push(JsonValue::MakeString(WideToUtf8(id)));
    }
    root.Set("linked_render_device_ids", std::move(linked_arr));

    JsonValue alias_arr = JsonValue::MakeArray();
    for (const auto& entry : cfg.device_aliases) {
        JsonValue obj = JsonValue::MakeObject();
        obj.Set("id",    JsonValue::MakeString(WideToUtf8(entry.id)));
        obj.Set("alias", JsonValue::MakeString(WideToUtf8(entry.alias)));
        alias_arr.Push(std::move(obj));
    }
    root.Set("device_aliases", std::move(alias_arr));

    JsonValue route_arr = JsonValue::MakeArray();
    for (const auto& route : cfg.saved_routes) {
        JsonValue obj = JsonValue::MakeObject();
        obj.Set("app_identity_key", JsonValue::MakeString(WideToUtf8(route.app_identity_key)));
        obj.Set("flow",             JsonValue::MakeInt(static_cast<int64_t>(route.flow)));
        obj.Set("endpoint_id",      JsonValue::MakeString(WideToUtf8(route.endpoint_id)));
        route_arr.Push(std::move(obj));
    }
    root.Set("saved_routes", std::move(route_arr));

    return root;
}

bool DeserializeMiniConfig(const JsonValue& root, MiniConfig& out_cfg) {
    if (!root.IsObject()) {
        return false;
    }

    MiniConfig cfg{};

    if (const JsonValue* v = root.Find("schema_version")) {
        if (!v->IsNumber()) return false;
        const int ver = v->AsInt(-1);
        if (ver < 1 || ver > kMiniConfigSchemaVersion) {
            return false; // Refuse unknown/future schema version so safety latch protects user data
        }
        cfg.schema_version = ver;
    }

    auto read_int = [&](const char* key, int& dst) {
        if (const JsonValue* v = root.Find(key); v && v->IsNumber()) {
            dst = v->AsInt(dst);
        }
    };
    auto read_u32 = [&](const char* key, uint32_t& dst) {
        if (const JsonValue* v = root.Find(key); v && v->IsNumber()) {
            const int64_t raw = v->AsInt64(-1);
            if (raw >= 0 && raw <= 0xFFFFFFFFLL) {
                dst = static_cast<uint32_t>(raw);
            }
        }
    };
    auto read_bool = [&](const char* key, bool& dst) {
        if (const JsonValue* v = root.Find(key); v && v->IsBool()) {
            dst = v->AsBool(dst);
        }
    };

    if (const JsonValue* v = root.Find("language"); v && v->IsString()) {
        cfg.language = v->AsString();
    }

    read_int("theme_mode",         cfg.theme_mode);
    read_int("accent_preset",      cfg.accent_preset);
    read_int("backdrop_mode",         cfg.backdrop_mode);
    read_int("background_opacity",    cfg.background_opacity);
    read_int("row_style",             cfg.row_style);
    read_bool("show_peak_meter",       cfg.show_peak_meter);
    read_bool("show_input_routing",    cfg.show_input_routing);
    read_bool("enable_app_forwarding", cfg.enable_app_forwarding);
    read_bool("devices_first_open_done", cfg.devices_first_open_done);
    read_bool("device_panel_open",     cfg.device_panel_open);
    read_int("panel_height_dip",   cfg.panel_height_dip);
    read_int("pos_mode",           cfg.pos_mode);
    read_int("custom_x_dip",       cfg.custom_x_dip);
    read_int("custom_y_dip",       cfg.custom_y_dip);
    read_int("tray_wheel_mode",    cfg.tray_wheel_mode);
    read_bool("tray_wheel_paused", cfg.tray_wheel_paused);
    read_int("volume_step",        cfg.volume_step);
    read_u32("hotkey_mods",        cfg.hotkey_mods);
    read_u32("hotkey_vk",          cfg.hotkey_vk);
    read_bool("launch_on_startup", cfg.launch_on_startup);

    if (const JsonValue* arr = root.Find("hidden_device_ids"); arr && arr->IsArray()) {
        for (const auto& elem : arr->AsArray()) {
            if (elem.IsString() && !elem.AsString().empty()) {
                cfg.hidden_device_ids.push_back(Utf8ToWide(elem.AsString()));
            }
        }
    }

    if (const JsonValue* arr = root.Find("linked_render_device_ids"); arr && arr->IsArray()) {
        for (const auto& elem : arr->AsArray()) {
            if (elem.IsString() && !elem.AsString().empty()) {
                cfg.linked_render_device_ids.push_back(Utf8ToWide(elem.AsString()));
            }
        }
    }

    if (const JsonValue* arr = root.Find("device_aliases"); arr && arr->IsArray()) {
        for (const auto& elem : arr->AsArray()) {
            if (!elem.IsObject()) continue;
            const JsonValue* id    = elem.Find("id");
            const JsonValue* alias = elem.Find("alias");
            if (id && id->IsString() && alias && alias->IsString()) {
                cfg.device_aliases.push_back(MiniConfig::DeviceAlias{
                    Utf8ToWide(id->AsString()),
                    Utf8ToWide(alias->AsString())
                });
            }
        }
    }

    if (const JsonValue* arr = root.Find("saved_routes"); arr && arr->IsArray()) {
        for (const auto& elem : arr->AsArray()) {
            if (!elem.IsObject()) continue;
            const JsonValue* key  = elem.Find("app_identity_key");
            const JsonValue* ep   = elem.Find("endpoint_id");
            const JsonValue* flow = elem.Find("flow");
            if (key && key->IsString() && ep && ep->IsString()) {
                const int flow_int = (flow && flow->IsNumber()) ? flow->AsInt(0) : 0;
                cfg.saved_routes.push_back(MiniConfig::SavedRoute{
                    Utf8ToWide(key->AsString()),
                    static_cast<uint8_t>(flow_int == 1 ? 1u : 0u),
                    Utf8ToWide(ep->AsString())
                });
            }
        }
    }

    SanitizeMiniConfig(cfg);
    out_cfg = std::move(cfg);
    return true;
}

ConfigStore::ConfigStore(std::wstring config_path, uint32_t debounce_ms) noexcept
    : config_path_(std::move(config_path)),
      debounce_ms_(debounce_ms) {}

ConfigStore::~ConfigStore() noexcept {
    Shutdown();
}

void ConfigStore::Initialize(std::wstring config_path, uint32_t debounce_ms) noexcept {
    Shutdown();
    SrwExclusiveGuard guard(lock_);
    config_path_        = std::move(config_path);
    debounce_ms_        = debounce_ms;
    config_             = MiniConfig{};
    last_load_status_   = ConfigLoadStatus::CreatedDefaults;
    quarantined_path_.clear();
    generation_         = 0;
    flushed_generation_ = 0;
    write_count_        = 0;
    deadline_tick_      = 0;
    last_write_error_   = ERROR_SUCCESS;
    dirty_              = false;
    stop_               = false;
    saves_blocked_      = false;
}

void ConfigStore::Shutdown() noexcept {
    // Stop and join the background worker first so no concurrent flush/mutation races shutdown.
    HANDLE thread_to_join = nullptr;
    {
        SrwExclusiveGuard guard(lock_);
        stop_ = true;
        cv_.WakeAll();
        thread_to_join = worker_thread_.Release();
    }
    if (thread_to_join != nullptr) {
        ::WaitForSingleObject(thread_to_join, INFINITE);
        ::CloseHandle(thread_to_join);
    }

    // Synchronously flush any pending unblocked mutation safely inside noexcept.
    try {
        (void)FlushNow(false);
    } catch (...) {
        SrwExclusiveGuard guard(lock_);
        last_write_error_ = ERROR_OUTOFMEMORY;
    }
}

ConfigLoadStatus ConfigStore::Load() {
    SrwExclusiveGuard io_guard(write_io_lock_);

    std::wstring path_copy;
    {
        SrwSharedGuard guard(lock_);
        path_copy = config_path_;
    }

    const std::wstring bak_path = path_copy + L".bak";
    MiniConfig loaded_cfg{};
    std::wstring quarantined;
    ConfigLoadStatus status = ConfigLoadStatus::CreatedDefaults;
    bool block_saves = false;
    bool repair_primary = false;

    const auto primary = TryLoadConfigFile(path_copy, loaded_cfg);
    if (primary == ConfigFileState::Loaded) {
        status = ConfigLoadStatus::LoadedPrimary;
    } else {
        // Only replace a missing file or a corrupt one that was safely quarantined.
        block_saves = primary == ConfigFileState::Unreadable ||
                      (primary == ConfigFileState::Corrupt && !QuarantineCorruptFile(path_copy, &quarantined));
        const auto backup = TryLoadConfigFile(bak_path, loaded_cfg);
        if (backup == ConfigFileState::Loaded) {
            status = ConfigLoadStatus::RecoveredFromBackup;
            repair_primary = !block_saves;
        } else if (primary != ConfigFileState::Missing || backup == ConfigFileState::Unreadable) {
            status = !quarantined.empty() ? ConfigLoadStatus::CorruptResetSafeLatch
                                          : ConfigLoadStatus::ReadErrorSafeLatch;
            block_saves = true;
        }
    }

    SanitizeMiniConfig(loaded_cfg);

    if (repair_primary && !path_copy.empty()) {
        const std::string json_text = WriteJson(SerializeMiniConfig(loaded_cfg), true, 2);
        AtomicWriteOptions opts{};
        opts.create_backup = false; // Preserve existing .bak until next user save
        (void)WriteFileAtomicUtf8(path_copy, json_text, opts);
    }

    {
        SrwExclusiveGuard guard(lock_);
        config_             = std::move(loaded_cfg);
        last_load_status_   = status;
        quarantined_path_   = std::move(quarantined);
        saves_blocked_      = block_saves;
        dirty_              = false;
        flushed_generation_ = generation_;
    }

    return status;
}

MiniConfig ConfigStore::Snapshot() const {
    SrwSharedGuard guard(lock_);
    return config_;
}

void ConfigStore::Update(const MiniConfig& next, bool schedule_save) {
    MiniConfig clean = next;
    SanitizeMiniConfig(clean);

    SrwExclusiveGuard guard(lock_);
    config_ = std::move(clean);
    ++generation_;
    if (schedule_save && !saves_blocked_) {
        ScheduleSaveLocked();
    }
}

bool ConfigStore::FlushNow(bool force) {
    SrwExclusiveGuard io_guard(write_io_lock_);

    MiniConfig to_write{};
    std::wstring path_copy;
    uint64_t target_gen = 0;

    {
        SrwExclusiveGuard guard(lock_);
        if (config_path_.empty()) {
            return false;
        }
        if (saves_blocked_) {
            return false;
        }
        if (!force && !dirty_ && flushed_generation_ >= generation_) {
            return true;
        }
        to_write   = config_;
        path_copy  = config_path_;
        target_gen = generation_;
        dirty_     = false;
    }

    const std::string json_text = WriteJson(SerializeMiniConfig(to_write), true, 2);
    const AtomicFileResult res  = WriteFileAtomicUtf8(path_copy, json_text);

    {
        SrwExclusiveGuard guard(lock_);
        last_write_error_ = res.win32_error;
        if (res.ok) {
            if (target_gen > flushed_generation_) {
                flushed_generation_ = target_gen;
            }
            ++write_count_;
        }
        // A failed generation remains unflushed for an explicit retry or shutdown.
        // Only a new mutation may schedule the worker again, including one during I/O.
    }

    return res.ok;
}

bool ConfigStore::IsSavesBlocked() const noexcept {
    SrwSharedGuard guard(lock_);
    return saves_blocked_;
}

void ConfigStore::ClearSavesBlocked() noexcept {
    SrwExclusiveGuard guard(lock_);
    saves_blocked_ = false;
}

ConfigLoadStatus ConfigStore::LastLoadStatus() const noexcept {
    SrwSharedGuard guard(lock_);
    return last_load_status_;
}

std::wstring ConfigStore::LastQuarantinedPath() const {
    SrwSharedGuard guard(lock_);
    return quarantined_path_;
}

uint64_t ConfigStore::WriteCount() const noexcept {
    SrwSharedGuard guard(lock_);
    return write_count_;
}

DWORD ConfigStore::LastWriteError() const noexcept {
    SrwSharedGuard guard(lock_);
    return last_write_error_;
}

void ConfigStore::ScheduleSaveLocked() noexcept {
    if (config_path_.empty() || stop_) {
        return;
    }
    dirty_ = true;
    deadline_tick_ = ::GetTickCount64() + static_cast<ULONGLONG>(debounce_ms_);
    EnsureWorkerStartedLocked();
    cv_.WakeOne();
}

void ConfigStore::EnsureWorkerStartedLocked() noexcept {
    if (worker_thread_ || stop_) {
        return;
    }
    HANDLE h = ::CreateThread(nullptr, 0, &ConfigStore::SaverThreadProc, this, 0, nullptr);
    if (h != nullptr) {
        worker_thread_.Reset(h);
    }
}

DWORD WINAPI ConfigStore::SaverThreadProc(LPVOID param) noexcept {
    auto* self = static_cast<ConfigStore*>(param);
    if (self != nullptr) {
        self->SaverLoop();
    }
    return 0;
}

void ConfigStore::SaverLoop() noexcept {
    while (true) {
        {
            SrwExclusiveGuard guard(lock_);
            while (!stop_) {
                if (!dirty_ || saves_blocked_) {
                    // ZERO idle wakeups: blocks INFINITE until a mutation or Shutdown() arrives
                    cv_.WaitExclusive(lock_, INFINITE);
                    continue;
                }
                const ULONGLONG now = ::GetTickCount64();
                if (now < deadline_tick_) {
                    const ULONGLONG rem = deadline_tick_ - now;
                    const DWORD wait_ms = rem > 60000ULL ? 60000u : static_cast<DWORD>(rem);
                    cv_.WaitExclusive(lock_, wait_ms);
                    continue;
                }
                break;
            }
            if (stop_) {
                return;
            }
        }

        // Perform serialized atomic write outside lock_ (FlushNow acquires write_io_lock_ -> lock_)
        try {
            (void)FlushNow(false);
        } catch (...) {
            // Never propagate C++ exceptions across Win32 thread entry boundary.
            // Only clear dirty_ if no newer mutation arrived while FlushNow was running.
            SrwExclusiveGuard guard(lock_);
            last_write_error_ = ERROR_OUTOFMEMORY;
        }
    }
}

} // namespace sr::platform
