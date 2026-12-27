#include "sr_test_kit.hpp"

#include "sr_platform/app_paths.hpp"
#include "sr_platform/atomic_file.hpp"
#include "sr_platform/autostart.hpp"
#include "sr_platform/com_ptr.hpp"
#include "sr_platform/config_store.hpp"
#include "sr_platform/volume_link.hpp"
#include "sr_platform/crash_dump.hpp"
#include "sr_platform/i18n.hpp"
#include "sr_platform/mini_json.hpp"
#include "sr_platform/ring_log.hpp"
#include "sr_platform/single_instance.hpp"
#include "sr_platform/win_raii.hpp"

#include <atomic>
#include <cstdio>

namespace {

using namespace sr::platform;

void DeleteDirectoryRecursive(const std::wstring& dir) {
    const std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE find = ::FindFirstFileW(pattern.c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
                continue;
            }
            const std::wstring child = dir + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                DeleteDirectoryRecursive(child);
            } else {
                ::SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                ::DeleteFileW(child.c_str());
            }
        } while (::FindNextFileW(find, &fd) != FALSE);
        ::FindClose(find);
    }
    ::RemoveDirectoryW(dir.c_str());
}

struct TempDir {
    std::wstring path;

    TempDir() {
        wchar_t base[MAX_PATH]{};
        const DWORD len = ::GetTempPathW(MAX_PATH, base);
        LARGE_INTEGER qpc{};
        ::QueryPerformanceCounter(&qpc);
        wchar_t sub[96]{};
        swprintf_s(
            sub,
            L"SonicRouteMiniTest_%lu_%lld",
            static_cast<unsigned long>(::GetCurrentProcessId()),
            static_cast<long long>(qpc.QuadPart));
        path.assign(base, len);
        if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
        path.append(sub);
        (void)EnsureDirectoryExists(path);
    }

    ~TempDir() {
        if (!path.empty()) {
            DeleteDirectoryRecursive(path);
        }
    }

    std::wstring Child(std::wstring_view name) const {
        return path + L"\\" + std::wstring(name);
    }
};

struct ScopedEnvVar {
    std::wstring name;
    bool         had_prev = false;
    std::wstring prev_val;

    explicit ScopedEnvVar(std::wstring var_name) : name(std::move(var_name)) {
        const DWORD needed = ::GetEnvironmentVariableW(name.c_str(), nullptr, 0);
        if (needed > 0) {
            had_prev = true;
            prev_val.resize(needed, L'\0');
            const DWORD written = ::GetEnvironmentVariableW(name.c_str(), prev_val.data(), needed);
            prev_val.resize(written);
        }
    }

    void Set(const wchar_t* val) {
        ::SetEnvironmentVariableW(name.c_str(), val);
    }

    ~ScopedEnvVar() {
        ::SetEnvironmentVariableW(name.c_str(), had_prev ? prev_val.c_str() : nullptr);
    }
};

uint32_t CountMatchingFiles(const std::wstring& dir, const wchar_t* pattern) {
    const std::wstring full = dir + L"\\" + pattern;
    WIN32_FIND_DATAW fd{};
    HANDLE find = ::FindFirstFileW(full.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return 0;
    uint32_t count = 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ++count;
        }
    } while (::FindNextFileW(find, &fd) != FALSE);
    ::FindClose(find);
    return count;
}

// ============================================================================
// 1. MiniJson Tests
// ============================================================================

SR_TEST(MiniJson, RoundtripAllTypes) {
    JsonValue obj = JsonValue::MakeObject();
    obj.Set("null_val", JsonValue::MakeNull());
    obj.Set("bool_t",   JsonValue::MakeBool(true));
    obj.Set("bool_f",   JsonValue::MakeBool(false));
    obj.Set("int_zero", JsonValue::MakeInt(0));
    obj.Set("int_neg",  JsonValue::MakeInt(-9876543210123LL));
    obj.Set("int_pos",  JsonValue::MakeInt(123456789012345LL));
    obj.Set("dbl_val",  JsonValue::MakeDouble(3.1415926535));
    obj.Set("ascii",    JsonValue::MakeString("quote:\" slash:\\ tab:\t nl:\n cr:\r ctrl:\x01"));
    obj.Set("zh",       JsonValue::MakeString(WideToUtf8(L"扬声器 · 蓝牙耳机 (中文测试)")));

    JsonValue arr = JsonValue::MakeArray();
    arr.Push(JsonValue::MakeInt(1));
    arr.Push(JsonValue::MakeString("two"));
    arr.Push(JsonValue::MakeArray());
    arr.Push(JsonValue::MakeObject());
    obj.Set("arr", std::move(arr));

    const std::string pretty = WriteJson(obj, true, 2, false);
    // Verify no UTF-8 BOM
    SR_REQUIRE(pretty.size() >= 3);
    SR_EXPECT_FALSE(static_cast<uint8_t>(pretty[0]) == 0xEFu &&
                    static_cast<uint8_t>(pretty[1]) == 0xBBu &&
                    static_cast<uint8_t>(pretty[2]) == 0xBFu);

    JsonValue parsed_pretty;
    JsonParseError err{};
    SR_REQUIRE(ParseJson(pretty, parsed_pretty, &err));
    SR_EXPECT_TRUE(parsed_pretty == obj);

    const std::string compact = WriteJson(obj, false, 0, false);
    JsonValue parsed_compact;
    SR_REQUIRE(ParseJson(compact, parsed_compact, &err));
    SR_EXPECT_TRUE(parsed_compact == obj);

    SR_EXPECT_TRUE(parsed_compact.Find("null_val")->IsNull());
    SR_EXPECT_EQ(parsed_compact.Find("bool_t")->AsBool(), true);
    SR_EXPECT_EQ(parsed_compact.Find("int_neg")->AsInt64(), -9876543210123LL);
    SR_EXPECT_NEAR(parsed_compact.Find("dbl_val")->AsDouble(), 3.1415926535, 1e-9);
    SR_EXPECT_EQ(Utf8ToWide(parsed_compact.Find("zh")->AsString()), std::wstring(L"扬声器 · 蓝牙耳机 (中文测试)"));
}

SR_TEST(MiniJson, UnicodeAndSurrogatePairs) {
    // \u4E2D\u6587 = "中文", \uD83D\uDE80 = U+1F680 (rocket), \uD834\uDD1E = U+1D11E (G clef)
    const char* input = R"({"bmp":"\u4E2D\u6587","rocket":"\uD83D\uDE80","clef":"\uD834\uDD1E","mix":"A\u00E9\uD83D\uDE80Z"})";
    JsonValue val;
    JsonParseError err{};
    SR_REQUIRE(ParseJson(input, val, &err));

    const std::string rocket_utf8 = "\xF0\x9F\x9A\x80";
    const std::string clef_utf8   = "\xF0\x9D\x84\x9E";
    SR_EXPECT_EQ(Utf8ToWide(val.Find("bmp")->AsString()), std::wstring(L"中文"));
    SR_EXPECT_EQ(val.Find("rocket")->AsString(), rocket_utf8);
    SR_EXPECT_EQ(val.Find("clef")->AsString(), clef_utf8);

    // Encode back with escape_non_ascii = true -> verifies \uXXXX + UTF-16 surrogate pair emission
    const std::string ascii_escaped = WriteJson(val, false, 0, true);
    SR_EXPECT_TRUE(ascii_escaped.find("\\u4e2d\\u6587") != std::string::npos);
    SR_EXPECT_TRUE(ascii_escaped.find("\\ud83d\\ude80") != std::string::npos);
    SR_EXPECT_TRUE(ascii_escaped.find("\\ud834\\udd1e") != std::string::npos);

    // Roundtrip the ASCII-escaped output back to identical JsonValue
    JsonValue reparsed;
    SR_REQUIRE(ParseJson(ascii_escaped, reparsed, &err));
    SR_EXPECT_TRUE(reparsed == val);
}

SR_TEST(MiniJson, DepthLimitEnforced) {
    // Exactly depth 16 should succeed
    std::string ok_arr = std::string(kJsonMaxDepth, '[') + std::string(kJsonMaxDepth, ']');
    JsonValue v;
    SR_EXPECT_TRUE(ParseJson(ok_arr, v));

    // Depth 17 must fail
    std::string deep_arr = std::string(kJsonMaxDepth + 1, '[') + std::string(kJsonMaxDepth + 1, ']');
    JsonParseError err{};
    SR_EXPECT_FALSE(ParseJson(deep_arr, v, &err));

    // Objects depth 16 ok, 17 fail
    std::string ok_obj;
    for (size_t i = 0; i < kJsonMaxDepth; ++i) ok_obj += "{\"a\":";
    ok_obj += "1";
    for (size_t i = 0; i < kJsonMaxDepth; ++i) ok_obj += "}";
    SR_EXPECT_TRUE(ParseJson(ok_obj, v));

    std::string deep_obj = "{\"x\":" + ok_obj + "}";
    SR_EXPECT_FALSE(ParseJson(deep_obj, v, &err));
}

SR_TEST(MiniJson, MaxInputSizeEnforced) {
    std::string huge;
    huge.reserve(kJsonMaxInputBytes + 16);
    huge.push_back('"');
    huge.append(kJsonMaxInputBytes, 'a');
    huge.push_back('"');

    JsonValue v;
    JsonParseError err{};
    SR_EXPECT_FALSE(ParseJson(huge, v, &err));
}

SR_TEST(MiniJson, MalformedRejection) {
    const char* bad_inputs[] = {
        "",
        "   ",
        "{",
        "[1,]",
        "{\"a\":1,}",
        "01",
        "-01",
        ".5",
        "1.",
        "+1",
        "1e",
        "1e+",
        "NaN",
        "Infinity",
        "true false",
        "{} 123",
        "\"unterminated",
        "\"bad\x07" "ctrl\"",
        "\"bad\\qescape\"",
        "\"\\u123\"",
        "\"\\uD800\"",           // lone high surrogate
        "\"\\uDC00\"",           // lone low surrogate
        "\"\\uD800\\u0041\"",    // high surrogate + non-low
        "\"\xFF\"",              // invalid UTF-8 byte
        "\"\xC0\xAF\"",          // overlong UTF-8
        "\"\xED\xA0\x80\"",      // UTF-8 encoded surrogate U+D800
        "\"\xE4\xB8\"",          // truncated 3-byte UTF-8
        "{1:2}",
        "{\"a\" 1}",
    };

    for (const char* bad : bad_inputs) {
        JsonValue v;
        JsonParseError err{};
        SR_EXPECT_FALSE(ParseJson(bad, v, &err));
    }

    // Duplicate keys: last key wins
    JsonValue dup;
    SR_REQUIRE(ParseJson(R"({"k":1,"k":2})", dup));
    SR_EXPECT_EQ(dup.Find("k")->AsInt(), 2);
    SR_EXPECT_EQ(dup.Size(), 1u);
}

// ============================================================================
// 2. AtomicFile Tests
// ============================================================================

SR_TEST(AtomicFile, CreateOverwriteAndBackup) {
    TempDir tmp;
    const std::wstring target = tmp.Child(L"nested\\sub\\config.json");
    const std::wstring bak    = target + L".bak";

    // Write 1: initial creation (creates parent dirs, no .bak yet)
    AtomicFileResult r1 = WriteFileAtomicUtf8(target, "{\"v\":1}\n");
    SR_REQUIRE(r1.ok);
    SR_EXPECT_TRUE(FileExists(target));
    SR_EXPECT_FALSE(FileExists(bak));

    std::string content;
    SR_REQUIRE(ReadFileUtf8(target, content));
    SR_EXPECT_EQ(content, std::string("{\"v\":1}\n"));

    // Write 2: overwrite -> target has v2, .bak has v1
    AtomicFileResult r2 = WriteFileAtomicUtf8(target, "{\"v\":2}\n");
    SR_REQUIRE(r2.ok);
    SR_EXPECT_TRUE(FileExists(bak));
    SR_REQUIRE(ReadFileUtf8(target, content));
    SR_EXPECT_EQ(content, std::string("{\"v\":2}\n"));
    SR_REQUIRE(ReadFileUtf8(bak, content));
    SR_EXPECT_EQ(content, std::string("{\"v\":1}\n"));

    // Write 3: overwrite -> target has v3, .bak has v2
    AtomicFileResult r3 = WriteFileAtomicUtf8(target, "{\"v\":3}\n");
    SR_REQUIRE(r3.ok);
    SR_REQUIRE(ReadFileUtf8(target, content));
    SR_EXPECT_EQ(content, std::string("{\"v\":3}\n"));
    SR_REQUIRE(ReadFileUtf8(bak, content));
    SR_EXPECT_EQ(content, std::string("{\"v\":2}\n"));

    // Zero leftover .tmp or .rollback files
    const std::wstring sub_dir = tmp.Child(L"nested\\sub");
    SR_EXPECT_EQ(CountMatchingFiles(sub_dir, L"*.tmp"), 0u);
    SR_EXPECT_EQ(CountMatchingFiles(sub_dir, L"*.rollback"), 0u);
}

SR_TEST(AtomicFile, QuarantineCorruptFileAndCollisionSuffix) {
    TempDir tmp;
    const std::wstring target = tmp.Child(L"config.json");

    SR_REQUIRE(WriteFileAtomicUtf8(target, "{bad-json-1").ok);
    std::wstring q1;
    SR_REQUIRE(QuarantineCorruptFile(target, &q1));
    SR_EXPECT_FALSE(FileExists(target));
    SR_EXPECT_TRUE(FileExists(q1));
    SR_EXPECT_TRUE(q1.find(L".corrupt-") != std::wstring::npos);

    std::string q1_text;
    SR_REQUIRE(ReadFileUtf8(q1, q1_text));
    SR_EXPECT_EQ(q1_text, std::string("{bad-json-1"));

    // Second quarantine within the same second must still succeed via collision suffix
    SR_REQUIRE(WriteFileAtomicUtf8(target, "{bad-json-2").ok);
    std::wstring q2;
    SR_REQUIRE(QuarantineCorruptFile(target, &q2));
    SR_EXPECT_TRUE(FileExists(q2));
    SR_EXPECT_NE(q1, q2);
}

SR_TEST(AtomicFile, LockedTargetPreservesOriginalAndCleansTmp) {
    TempDir tmp;
    const std::wstring target = tmp.Child(L"locked.json");
    SR_REQUIRE(WriteFileAtomicUtf8(target, "{\"original\":true}\n").ok);

    // Hold an exclusive lock on target so ReplaceFileW hits ERROR_SHARING_VIOLATION (32)
    UniqueFileHandle lock_h(::CreateFileW(
        target.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    SR_REQUIRE(static_cast<bool>(lock_h));

    const AtomicFileResult res = WriteFileAtomicUtf8(target, "{\"new\":true}\n");
    SR_EXPECT_FALSE(res.ok);
    SR_EXPECT_NE(res.win32_error, static_cast<DWORD>(ERROR_SUCCESS));

    lock_h.Reset();

    // Original file must remain intact and zero stray temp files left behind
    std::string content;
    SR_REQUIRE(ReadFileUtf8(target, content));
    SR_EXPECT_EQ(content, std::string("{\"original\":true}\n"));
    SR_EXPECT_EQ(CountMatchingFiles(tmp.path, L"*.tmp"), 0u);
    SR_EXPECT_EQ(CountMatchingFiles(tmp.path, L"*.rollback"), 0u);
}

// ============================================================================
// 3. AppPaths Tests
// ============================================================================

SR_TEST(AppPaths, AbsolutePathValidation) {
    SR_EXPECT_TRUE(IsAbsoluteWindowsPath(L"C:\\SonicRoute"));
    SR_EXPECT_TRUE(IsAbsoluteWindowsPath(L"d:/data/mini"));
    SR_EXPECT_TRUE(IsAbsoluteWindowsPath(L"\\\\server\\share\\mini"));
    SR_EXPECT_TRUE(IsAbsoluteWindowsPath(L"\\\\?\\C:\\LongPath\\Mini"));

    SR_EXPECT_FALSE(IsAbsoluteWindowsPath(L""));
    SR_EXPECT_FALSE(IsAbsoluteWindowsPath(L"relative\\dir"));
    SR_EXPECT_FALSE(IsAbsoluteWindowsPath(L"C:drive_relative"));
    SR_EXPECT_FALSE(IsAbsoluteWindowsPath(L"\\rooted_relative"));
    SR_EXPECT_FALSE(IsAbsoluteWindowsPath(L"\\\\onlyserver"));
}

SR_TEST(AppPaths, EnvOverridePrecedenceAndRelativeReject) {
    ScopedEnvVar env(L"SONICROUTE_MINI_DATA_DIR");
    TempDir tmp;
    const std::wstring custom_dir = tmp.Child(L"custom_data");

    // Relative override MUST fail
    env.Set(L"relative\\not_allowed");
    AppPaths paths{};
    SR_EXPECT_FALSE(ResolveAppPaths(paths));

    // Absolute override MUST succeed with EnvOverride mode
    env.Set(custom_dir.c_str());
    SR_REQUIRE(ResolveAppPaths(paths));
    SR_EXPECT_EQ(paths.mode, DataDirMode::EnvOverride);
    SR_EXPECT_EQ(paths.data_dir, custom_dir);
    SR_EXPECT_EQ(paths.config_path, custom_dir + L"\\config.json");
    SR_EXPECT_TRUE(DirectoryExists(custom_dir));
}

// ============================================================================
// 4. ConfigStore Tests
// ============================================================================

SR_TEST(ConfigStore, LoadSaveFullRoundtripAndSanitize) {
    TempDir tmp;
    const std::wstring cfg_path = tmp.Child(L"config.json");

    MiniConfig written{};
    {
        ConfigStore store(cfg_path, 250);
        SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::CreatedDefaults);
        SR_EXPECT_FALSE(store.IsSavesBlocked());

        // Verify Mini defaults: Compact row style, Ctrl+Alt+Space hotkey, App Forwarding enabled, unset custom pos
        const MiniConfig def_cfg = store.Snapshot();
        SR_EXPECT_EQ(def_cfg.row_style, 1);
        SR_EXPECT_EQ(def_cfg.background_opacity, 50);
        SR_EXPECT_TRUE(def_cfg.enable_app_forwarding);
        SR_EXPECT_FALSE(def_cfg.devices_first_open_done);
        SR_EXPECT_FALSE(def_cfg.device_panel_open);
        SR_EXPECT_EQ(def_cfg.custom_x_dip, -1);
        SR_EXPECT_EQ(def_cfg.custom_y_dip, -1);
        SR_EXPECT_EQ(def_cfg.hotkey_mods, static_cast<uint32_t>(MOD_CONTROL | MOD_ALT));
        SR_EXPECT_EQ(def_cfg.hotkey_vk, static_cast<uint32_t>(VK_SPACE));

        store.Modify([](MiniConfig& c) {
            c.language                = "zh-CN";
            c.theme_mode              = 2;
            c.accent_preset           = 3;
            c.backdrop_mode           = 1;
            c.background_opacity      = 145; // clamped to 100
            c.row_style               = 1;
            c.show_peak_meter         = false;
            c.show_input_routing      = true;
            c.enable_app_forwarding   = false; // always forced true as core baseline feature
            c.devices_first_open_done = true;
            c.device_panel_open       = true;
            c.panel_height_dip   = 9999; // clamped to 850
            c.pos_mode           = 1;
            c.custom_x_dip       = 1280;
            c.custom_y_dip       = 640;
            c.tray_wheel_mode    = 2;
            c.tray_wheel_paused  = true;
            c.volume_step        = 0;    // clamped to 1
            c.hotkey_mods        = MOD_CONTROL | MOD_ALT;
            c.hotkey_vk          = VK_SPACE;
            c.launch_on_startup  = true;
            c.hidden_device_ids  = {L"{0.0.0.00000000}.{dev-1}", L"{0.0.0.00000000}.{DEV-1}", L""};
            c.linked_render_device_ids = {
                L"{0.0.0.00000000}.{dev-a}",
                L"{0.0.0.00000000}.{DEV-A}",
                L"{0.0.1.00000000}.{mic-1}", // capture endpoint rejected
                L"{0.0.0.00000000}.{dev-b}",
                L""
            };
            c.device_aliases     = {
                {L"{dev-a}", L"桌面音箱"},
                {L"{DEV-A}", L"主音箱 (覆盖)"},
                {L"{dev-b}", L"无线耳机"},
            };
            c.saved_routes = {
                {L"exe:C:\\Apps\\Music.exe", 0, L"{dev-a}"},
                {L"app:SpotifyAB.SpotifyMusic", 1, L"{mic-1}"},
            };
        });

        SR_REQUIRE(store.FlushNow());
        written = store.Snapshot();
        SR_EXPECT_EQ(written.background_opacity, 100);
        SR_EXPECT_TRUE(written.enable_app_forwarding);
        SR_EXPECT_TRUE(written.devices_first_open_done);
        SR_EXPECT_TRUE(written.device_panel_open);
        SR_EXPECT_EQ(written.panel_height_dip, 850);
        SR_EXPECT_EQ(written.volume_step, 1);
        SR_EXPECT_EQ(written.hidden_device_ids.size(), 1u);
        SR_EXPECT_EQ(written.linked_render_device_ids.size(), 2u);
        SR_EXPECT_EQ(written.device_aliases.size(), 2u);
        SR_EXPECT_EQ(written.device_aliases[0].alias, std::wstring(L"主音箱 (覆盖)"));
    }

    // Reload from disk in fresh ConfigStore
    ConfigStore reloaded(cfg_path, 250);
    SR_EXPECT_EQ(reloaded.Load(), ConfigLoadStatus::LoadedPrimary);
    SR_EXPECT_FALSE(reloaded.IsSavesBlocked());
    SR_EXPECT_TRUE(reloaded.Snapshot() == written);
}

SR_TEST(ConfigStore, DebouncedCoalescingSingleWrite) {
    TempDir tmp;
    const std::wstring cfg_path = tmp.Child(L"coalesce.json");

    ConfigStore store(cfg_path, 60);
    SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::CreatedDefaults);

    for (int i = 1; i <= 20; ++i) {
        store.Modify([i](MiniConfig& c) {
            c.volume_step = i;
        });
        ::Sleep(2);
    }

    // Wait for single debounced flush to complete
    const ULONGLONG deadline = ::GetTickCount64() + 1500ULL;
    while (store.WriteCount() == 0 && ::GetTickCount64() < deadline) {
        ::Sleep(15);
    }
    ::Sleep(80); // Confirm no extra spurious writes occur

    SR_EXPECT_EQ(store.WriteCount(), 1ULL);
    store.Shutdown();

    ConfigStore verify(cfg_path, 60);
    SR_EXPECT_EQ(verify.Load(), ConfigLoadStatus::LoadedPrimary);
    SR_EXPECT_EQ(verify.Snapshot().volume_step, 20);
}

SR_TEST(ConfigStore, FailedSaveSleepsUntilMutationOrExplicitRetry) {
    TempDir tmp;
    const std::wstring path = tmp.Child(L"locked.json");
    SR_REQUIRE(WriteFileAtomicUtf8(path, "{}").ok);
    ConfigStore store(path, 10);
    SR_REQUIRE_EQ(store.Load(), ConfigLoadStatus::LoadedPrimary);
    for (int step : {8, 12}) {
        UniqueFileHandle lock(::CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr,
                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        SR_REQUIRE(static_cast<bool>(lock));
        store.Modify([step](MiniConfig& c) { c.volume_step = step; });
        const ULONGLONG deadline = ::GetTickCount64() + 2000ULL;
        while (store.LastWriteError() == ERROR_SUCCESS && ::GetTickCount64() < deadline) {
            ::Sleep(5);
        }
        SR_REQUIRE(store.LastWriteError() != ERROR_SUCCESS);
        const auto before = store.WriteCount();
        lock.Reset();
        ::Sleep(120);
        SR_EXPECT_EQ(store.WriteCount(), before);
        if (step == 8) {
            SR_REQUIRE(store.FlushNow());
        } else {
            store.Modify([](MiniConfig& c) { c.volume_step = 13; });
            const ULONGLONG retry = ::GetTickCount64() + 2000ULL;
            while (store.WriteCount() == before && ::GetTickCount64() < retry) ::Sleep(5);
        }
        SR_EXPECT_EQ(store.LastWriteError(), ERROR_SUCCESS);
        SR_EXPECT_EQ(store.WriteCount(), before + 1);
    }
    ConfigStore check(path);
    SR_REQUIRE_EQ(check.Load(), ConfigLoadStatus::LoadedPrimary);
    SR_EXPECT_EQ(check.Snapshot().volume_step, 13);
}

SR_TEST(ConfigStore, UnreadablePrimaryMakesBackupReadOnly) {
    TempDir tmp;
    const std::wstring path = tmp.Child(L"config.json");
    SR_REQUIRE(WriteFileAtomicUtf8(path, R"({"volume_step":6})").ok);
    SR_REQUIRE(WriteFileAtomicUtf8(path, R"({"volume_step":17})").ok);
    UniqueFileHandle lock(::CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    SR_REQUIRE(static_cast<bool>(lock));
    ConfigStore store(path);
    SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::RecoveredFromBackup);
    SR_EXPECT_EQ(store.Snapshot().volume_step, 6);
    SR_EXPECT_TRUE(store.IsSavesBlocked());
    lock.Reset();
    store.Modify([](MiniConfig& c) { c.theme_mode = 1; });
    SR_EXPECT_FALSE(store.FlushNow(true));
    SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::LoadedPrimary);
    SR_EXPECT_FALSE(store.IsSavesBlocked());
    SR_EXPECT_EQ(store.Snapshot().volume_step, 17);
}

SR_TEST(ConfigStore, CorruptRecoveryFromBackup) {
    TempDir tmp;
    const std::wstring cfg_path = tmp.Child(L"config.json");

    {
        ConfigStore store(cfg_path, 250);
        SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::CreatedDefaults);
        store.Modify([](MiniConfig& c) { c.volume_step = 7; c.theme_mode = 1; });
        SR_REQUIRE(store.FlushNow()); // v1 -> primary
        store.Modify([](MiniConfig& c) { c.volume_step = 13; c.theme_mode = 2; });
        SR_REQUIRE(store.FlushNow()); // v2 -> primary, v1 -> .bak
    }

    // Corrupt primary config.json on disk directly
    AtomicWriteOptions no_bak{};
    no_bak.create_backup = false;
    SR_REQUIRE(WriteFileAtomicUtf8(cfg_path, "{corrupted json!!!", no_bak).ok);

    ConfigStore recovered(cfg_path, 250);
    SR_EXPECT_EQ(recovered.Load(), ConfigLoadStatus::RecoveredFromBackup);
    SR_EXPECT_FALSE(recovered.IsSavesBlocked());
    SR_EXPECT_FALSE(recovered.LastQuarantinedPath().empty());
    SR_EXPECT_TRUE(FileExists(recovered.LastQuarantinedPath()));
    SR_EXPECT_EQ(recovered.Snapshot().volume_step, 7);
    SR_EXPECT_EQ(recovered.Snapshot().theme_mode, 1);

    // Primary should now be repaired and reload cleanly
    ConfigStore verify(cfg_path, 250);
    SR_EXPECT_EQ(verify.Load(), ConfigLoadStatus::LoadedPrimary);
    SR_EXPECT_EQ(verify.Snapshot().volume_step, 7);
}

SR_TEST(ConfigStore, CorruptWithoutBackupEngagesSafetyLatch) {
    TempDir tmp;
    const std::wstring cfg_path = tmp.Child(L"config.json");

    AtomicWriteOptions no_bak{};
    no_bak.create_backup = false;
    SR_REQUIRE(WriteFileAtomicUtf8(cfg_path, "{totally broken", no_bak).ok);

    ConfigStore store(cfg_path, 50);
    SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::CorruptResetSafeLatch);
    SR_EXPECT_TRUE(store.IsSavesBlocked());
    SR_EXPECT_TRUE(FileExists(store.LastQuarantinedPath()));
    SR_EXPECT_FALSE(FileExists(cfg_path)); // Quarantined out of the way, NOT overwritten

    // Mutations while latched must NOT overwrite disk
    store.Modify([](MiniConfig& c) { c.volume_step = 9; });
    SR_EXPECT_FALSE(store.FlushNow());
    SR_EXPECT_FALSE(FileExists(cfg_path));

    // Clearing latch permits saving again
    store.ClearSavesBlocked();
    SR_EXPECT_FALSE(store.IsSavesBlocked());
    SR_REQUIRE(store.FlushNow(true));
    SR_EXPECT_TRUE(FileExists(cfg_path));
}

SR_TEST(ConfigStore, FutureSchemaVersionTriggersSafetyLatch) {
    TempDir tmp;
    const std::wstring cfg_path = tmp.Child(L"config.json");

    AtomicWriteOptions no_bak{};
    no_bak.create_backup = false;
    SR_REQUIRE(WriteFileAtomicUtf8(cfg_path, R"({"schema_version":99,"volume_step":10})", no_bak).ok);

    ConfigStore store(cfg_path, 50);
    SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::ReadErrorSafeLatch);
    SR_EXPECT_TRUE(store.IsSavesBlocked());
    SR_EXPECT_TRUE(store.LastQuarantinedPath().empty());
    SR_REQUIRE(WriteFileAtomicUtf8(cfg_path + L".bak", R"({"volume_step":2})").ok);
    SR_EXPECT_EQ(store.Load(), ConfigLoadStatus::RecoveredFromBackup);
    SR_EXPECT_TRUE(store.IsSavesBlocked());
    SR_EXPECT_FALSE(store.FlushNow(true));
    std::string content;
    SR_REQUIRE(ReadFileUtf8(cfg_path, content));
    SR_EXPECT_EQ(content, R"({"schema_version":99,"volume_step":10})");
}

// ============================================================================
// 5. I18n Tests
// ============================================================================

SR_TEST(I18n, CompletenessLanguageSwitchAndFormatStr) {
    const size_t total = static_cast<size_t>(StrId::Count);
    SR_REQUIRE(total > 80u);

    for (size_t i = 0; i < total; ++i) {
        const auto id = static_cast<StrId>(i);
        SR_EXPECT_FALSE(TrFor(Language::ZhCn, id).empty());
        SR_EXPECT_FALSE(TrFor(Language::EnUs, id).empty());
    }

    SR_EXPECT_EQ(SetLanguage("zh-CN"), Language::ZhCn);
    SR_EXPECT_EQ(GetActiveLanguageTag(), std::string_view("zh-CN"));
    SR_EXPECT_EQ(Tr(StrId::MasterVolume), std::wstring_view(L"主音量"));

    SR_EXPECT_EQ(SetLanguage("en-US"), Language::EnUs);
    SR_EXPECT_EQ(GetActiveLanguageTag(), std::string_view("en-US"));
    SR_EXPECT_EQ(Tr(StrId::MasterVolume), std::wstring_view(L"Master Volume"));

    wchar_t buf[128]{};
    const size_t n = FormatStr(buf, std::size(buf), StrId::TrayTooltipFormat, L"Headphones", 75);
    SR_EXPECT_TRUE(n > 0);
    SR_EXPECT_EQ(std::wstring_view(buf, n), std::wstring_view(L"SonicRoute Mini — Headphones (75%)"));

    // Verify safe truncation into tiny stack buffer
    wchar_t tiny[8]{};
    const size_t tn = FormatStr(tiny, std::size(tiny), StrId::TrayTooltipFormat, L"Headphones", 75);
    SR_EXPECT_EQ(tn, 7u);
    SR_EXPECT_EQ(tiny[7], L'\0');

    // Auto-detect should resolve cleanly to ZhCn or EnUs
    const Language auto_lang = SetLanguage("");
    SR_EXPECT_TRUE(auto_lang == Language::ZhCn || auto_lang == Language::EnUs);
}

// ============================================================================
// 6. RingLog Tests
// ============================================================================

SR_TEST(RingLog, WraparoundPreservesLatest256InOrder) {
    ClearRingLog();
    SR_EXPECT_EQ(RingLogTotalCount(), 0ULL);

    constexpr int kTotalWrites = 600;
    for (int i = 0; i < kTotalWrites; ++i) {
        LogFmt(LogLevel::Info, "wrap", "msg-%d", i);
    }
    SR_EXPECT_EQ(RingLogTotalCount(), static_cast<uint64_t>(kTotalWrites));

    RingLogEntry entries[kRingLogCapacity]{};
    const size_t count = CopyRingLogEntries(entries, kRingLogCapacity);
    SR_REQUIRE_EQ(count, kRingLogCapacity);

    const uint64_t expected_first = static_cast<uint64_t>(kTotalWrites - static_cast<int>(kRingLogCapacity));
    for (size_t i = 0; i < count; ++i) {
        SR_EXPECT_EQ(entries[i].seq, expected_first + i);
        char expected_msg[32]{};
        _snprintf_s(expected_msg, sizeof(expected_msg), _TRUNCATE, "msg-%llu",
                    static_cast<unsigned long long>(expected_first + i));
        SR_EXPECT_EQ(std::string_view(entries[i].msg), std::string_view(expected_msg));
    }
}

SR_TEST(RingLog, DumpToFileAndRetainsMax5Files) {
    TempDir tmp;
    const std::wstring logs_dir = tmp.Child(L"logs");

    ClearRingLog();
    Log(LogLevel::Info, "test", "hello ring log");
    Log(LogLevel::Warn, "audio", "sample warning\nwith newline");

    std::wstring last_path;
    for (int i = 1; i <= 8; ++i) {
        wchar_t fname[64]{};
        swprintf_s(fname, L"diag-%02d.log", i);
        last_path = logs_dir + L"\\" + fname;
        SR_REQUIRE(DumpToFile(last_path.c_str(), 5));
        ::Sleep(16); // Ensure distinct filesystem timestamps
    }

    SR_EXPECT_EQ(CountMatchingFiles(logs_dir, L"*.log"), 5u);
    SR_EXPECT_TRUE(FileExists(last_path));

    std::string dumped;
    SR_REQUIRE(ReadFileUtf8(last_path, dumped));
    SR_EXPECT_TRUE(dumped.find("hello ring log") != std::string::npos);
    SR_EXPECT_TRUE(dumped.find("sample warning with newline") != std::string::npos);
}

// ============================================================================
// 7. SingleInstance, WinRaii & ComPtr Tests
// ============================================================================

SR_TEST(WinRaii, Utf8WideAndCaseInsensitiveHash) {
    const std::wstring orig = L"SonicRoute 迷你路由 \U0001F680";
    const std::string utf8  = WideToUtf8(orig);
    SR_EXPECT_EQ(Utf8ToWide(utf8), orig);

    SR_EXPECT_EQ(
        Fnv1a64WideInsensitive(L"C:\\Users\\Test\\SonicRoute"),
        Fnv1a64WideInsensitive(L"c:\\users\\test\\sonicroute"));
    SR_EXPECT_NE(
        Fnv1a64WideInsensitive(L"C:\\DirA"),
        Fnv1a64WideInsensitive(L"C:\\DirB"));
}

namespace {

struct MockIpcHostState {
    std::wstring       window_name;
    UniqueHandle       ready_event;
    std::atomic<HWND>  hwnd{nullptr};
    std::atomic<int>   received_count{0};
    std::atomic<uint32_t> last_cmd{0};
    std::atomic<bool> skip_reply{false};
};

LRESULT CALLBACK MockHostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* state = reinterpret_cast<MockIpcHostState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (msg == WM_COPYDATA && state != nullptr) {
        IpcReceivedCommand cmd{};
        if (TryParseIpcCopyData(lp, cmd)) {
            state->last_cmd.store(static_cast<uint32_t>(cmd.kind), std::memory_order_release);
            state->received_count.fetch_add(1, std::memory_order_acq_rel);
            if (cmd.kind == IpcCommandKind::Status && !cmd.reply_pipe_name.empty() && !state->skip_reply.load()) {
                (void)WriteIpcReply(cmd.reply_pipe_name, R"({"ok":true,"status":"running"})");
            }
            if (cmd.kind == IpcCommandKind::Exit) {
                ::PostQuitMessage(0);
            }
            return TRUE;
        }
        return FALSE;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

DWORD WINAPI MockHostThreadProc(LPVOID param) {
    auto* state = static_cast<MockIpcHostState*>(param);
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &MockHostWndProc;
    wc.hInstance     = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = state->window_name.c_str();
    ::RegisterClassExW(&wc);

    HWND hwnd = ::CreateWindowExW(
        0,
        state->window_name.c_str(),
        state->window_name.c_str(),
        0,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        wc.hInstance,
        state);
    state->hwnd.store(hwnd, std::memory_order_release);
    ::SetEvent(state->ready_event.Get());

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    if (hwnd != nullptr) {
        ::DestroyWindow(hwnd);
    }
    ::UnregisterClassW(state->window_name.c_str(), wc.hInstance);
    return 0;
}

class MockComObject final : public IUnknown {
public:
    explicit MockComObject(int* alive_counter) noexcept : alive_(alive_counter) {
        ++(*alive_);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (next == 0) {
            --(*alive_);
            delete this;
        }
        return next;
    }

private:
    std::atomic<LONG> ref_{1};
    int*              alive_ = nullptr;
};

} // namespace

SR_TEST(SingleInstance, MutexNamesAndStatusIpcRoundtrip) {
    TempDir tmp;
    const InstanceNames n1 = BuildInstanceNames(tmp.path + L"\\");
    const InstanceNames n2 = BuildInstanceNames(tmp.path);
    SR_EXPECT_EQ(n1.dir_hash, n2.dir_hash);
    SR_EXPECT_EQ(n1.mutex_name, n2.mutex_name);
    SR_EXPECT_TRUE(n1.mutex_name.rfind(L"Local\\SonicRouteMini_Inst_", 0) == 0);
    SR_EXPECT_TRUE(n1.host_window_name.rfind(L"SonicRouteMini_Host_", 0) == 0);

    SingleInstanceGuard g1;
    SingleInstanceGuard g2;
    DWORD err = ERROR_SUCCESS;
    SR_REQUIRE(g1.TryAcquire(tmp.path, &err));
    SR_EXPECT_TRUE(g1.IsPrimary());
    SR_EXPECT_FALSE(g2.TryAcquire(tmp.path, &err));
    SR_EXPECT_EQ(err, static_cast<DWORD>(ERROR_ALREADY_EXISTS));

    // Spin up a temporary hidden host window and verify Status one-shot pipe IPC + Exit
    MockIpcHostState host{};
    host.window_name = g1.Names().host_window_name;
    host.ready_event.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    UniqueHandle thread(::CreateThread(nullptr, 0, &MockHostThreadProc, &host, 0, nullptr));
    SR_REQUIRE(static_cast<bool>(thread));
    SR_REQUIRE_EQ(::WaitForSingleObject(host.ready_event.Get(), 3000), static_cast<DWORD>(WAIT_OBJECT_0));
    SR_REQUIRE(host.hwnd.load(std::memory_order_acquire) != nullptr);

    std::string reply;
    SR_REQUIRE(SendCommandToPrimary(tmp.path, IpcCommandKind::Status, &reply, 3000));
    SR_EXPECT_EQ(reply, std::string(R"({"ok":true,"status":"running"})"));

    // A WM_COPYDATA acknowledgement is insufficient if the requested status never arrives.
    host.skip_reply.store(true);
    SR_EXPECT_FALSE(SendCommandToPrimary(tmp.path, IpcCommandKind::Status, &reply, 100));
    SR_EXPECT_TRUE(reply.empty());
    host.skip_reply.store(false);
    SR_EXPECT_TRUE(SendCommandToPrimary(tmp.path, IpcCommandKind::Status, &reply, 3000));
    SR_EXPECT_FALSE(reply.empty());

    SR_REQUIRE(SendCommandToPrimary(tmp.path, IpcCommandKind::Exit, nullptr, 3000));
    SR_EXPECT_EQ(::WaitForSingleObject(thread.Get(), 3000), static_cast<DWORD>(WAIT_OBJECT_0));
    SR_EXPECT_EQ(host.received_count.load(std::memory_order_acquire), 4);

    g1.Release();
    SR_EXPECT_TRUE(g2.TryAcquire(tmp.path, &err));
}

SR_TEST(ComPtr, LifecycleRefCountsAndAs) {
    int alive = 0;
    {
        sr::ComPtr<IUnknown> p1;
        p1.Attach(new MockComObject(&alive));
        SR_EXPECT_EQ(alive, 1);
        SR_EXPECT_TRUE(static_cast<bool>(p1));

        sr::ComPtr<IUnknown> p2 = p1;
        SR_EXPECT_EQ(p1.Get(), p2.Get());

        sr::ComPtr<IUnknown> p3;
        SR_EXPECT_EQ(p1.As(p3), S_OK);
        SR_EXPECT_EQ(p3.Get(), p1.Get());

        sr::ComPtr<IUnknown> p4 = std::move(p2);
        SR_EXPECT_EQ(p2.Get(), nullptr);
        SR_EXPECT_EQ(p4.Get(), p1.Get());

        IUnknown* raw = p4.Detach();
        SR_EXPECT_EQ(p4.Get(), nullptr);
        raw->Release();

        p1.Reset();
        SR_EXPECT_EQ(alive, 1); // p3 still holds ref
    }
    SR_EXPECT_EQ(alive, 0);
}

SR_TEST(Autostart, CommandLineFormat) {
    SR_EXPECT_EQ(
        BuildAutostartCommandLine(L"C:\\Tools\\SonicRouteMini.exe"),
        std::wstring(L"\"C:\\Tools\\SonicRouteMini.exe\" --minimized"));
}

SR_TEST(CrashDump, InstallDoesNotEagerlyLoadDbghelp) {
    TempDir tmp;
    const std::wstring crash_dir = tmp.Child(L"crashes");
    InstallCrashHandler(crash_dir.c_str(), L"1.0.0");
    SR_EXPECT_EQ(::GetModuleHandleW(L"dbghelp.dll"), static_cast<HMODULE>(nullptr));
    UninstallCrashHandler();
}

SR_TEST(VolumeLink, RelativeDragMuteAndOfflinePeerParity) {
    LinkedVolumePlanner planner;
    const std::vector<std::wstring> selection = { L"{out-a}", L"{out-b}", L"{out-c}", L"{out-off}" };
    std::vector<LinkedEndpointState> eps = {
        { L"{out-a}",   80, false, true  },
        { L"{out-b}",   60, false, true  },
        { L"{out-c}",   20, true,  true  },
        { L"{out-off}", 50, false, false }, // offline peer skipped
        { L"{out-solo}",90, false, true  }, // unselected device unaffected
    };
    std::vector<LinkedWriteAction> acts;

    // 1. Editing an unselected device must NOT propagate to linked selection
    planner.PlanEndpointWrite(selection, L"{out-solo}", eps, 50, LinkedMuteOp::Unchanged, false, acts);
    SR_REQUIRE(acts.size() == 1u);
    SR_EXPECT_EQ(acts[0].id, std::wstring(L"{out-solo}"));
    SR_EXPECT_EQ(acts[0].target_pct, 50);

    // 2. Continuous drag down past out-c floor (0%), then back up: preserves original start offsets with zero drift!
    planner.BeginDrag();
    planner.PlanEndpointWrite(selection, L"{out-a}", eps, 50, LinkedMuteOp::Unchanged, true, acts);
    SR_REQUIRE(acts.size() == 3u); // out-a -> 50, out-b -> 30, out-c -> 0 (out-off skipped)
    SR_EXPECT_EQ(acts[0].target_pct, 50);
    SR_EXPECT_EQ(acts[1].id, std::wstring(L"{out-b}"));
    SR_EXPECT_EQ(acts[1].target_pct, 30);
    SR_EXPECT_EQ(acts[2].id, std::wstring(L"{out-c}"));
    SR_EXPECT_EQ(acts[2].target_pct, 0);

    // Simulate applied values, then drag back up by +10 (to 60, still -20 from 80 start -> out-c must stay at 0!)
    eps[0].volume_pct = 50;
    eps[1].volume_pct = 30;
    eps[2].volume_pct = 0;
    planner.PlanEndpointWrite(selection, L"{out-a}", eps, 60, LinkedMuteOp::Unchanged, true, acts);
    SR_REQUIRE(acts.size() == 2u); // out-a -> 60, out-b -> 40; out-c stays 0 (no drift!)
    SR_EXPECT_EQ(acts[0].target_pct, 60);
    SR_EXPECT_EQ(acts[1].id, std::wstring(L"{out-b}"));
    SR_EXPECT_EQ(acts[1].target_pct, 40);

    // Drag further up to 70 (-10 from 80 start -> out-c recovers cleanly to 10!)
    eps[0].volume_pct = 60;
    eps[1].volume_pct = 40;
    planner.PlanEndpointWrite(selection, L"{out-a}", eps, 70, LinkedMuteOp::Unchanged, true, acts);
    SR_REQUIRE(acts.size() == 3u);
    SR_EXPECT_EQ(acts[0].target_pct, 70);
    SR_EXPECT_EQ(acts[1].target_pct, 50);
    SR_EXPECT_EQ(acts[2].id, std::wstring(L"{out-c}"));
    SR_EXPECT_EQ(acts[2].target_pct, 10);
    planner.EndDrag();

    // 3. Synchronized mute toggle: out-a is unmuted -> toggles to Mute; out-b becomes Mute; out-c already muted (skipped)
    planner.PlanEndpointWrite(selection, L"{out-a}", eps, -1, LinkedMuteOp::Toggle, false, acts);
    SR_REQUIRE(acts.size() == 2u);
    SR_EXPECT_EQ(acts[0].id, std::wstring(L"{out-a}"));
    SR_EXPECT_EQ(acts[0].mute_op, LinkedMuteOp::Mute);
    SR_EXPECT_EQ(acts[1].id, std::wstring(L"{out-b}"));
    SR_EXPECT_EQ(acts[1].mute_op, LinkedMuteOp::Mute);

    // 4. Single-device selection never propagates
    const std::vector<std::wstring> single_sel = { L"{out-a}" };
    planner.PlanEndpointWrite(single_sel, L"{out-a}", eps, 40, LinkedMuteOp::Unchanged, false, acts);
    SR_REQUIRE(acts.size() == 1u);

    // 5. Missing or offline source must NEVER fabricate src_before_pct = 0 and blast online peers upward
    planner.PlanEndpointWrite(selection, L"{out-off}", eps, 80, LinkedMuteOp::Unchanged, false, acts);
    SR_REQUIRE(acts.size() == 1u);
    SR_EXPECT_EQ(acts[0].id, std::wstring(L"{out-off}"));
    SR_EXPECT_EQ(acts[0].target_pct, 80);

    const std::vector<std::wstring> missing_sel = { L"{out-missing}", L"{out-a}", L"{out-b}" };
    planner.PlanEndpointWrite(missing_sel, L"{out-missing}", eps, 75, LinkedMuteOp::Unchanged, false, acts);
    SR_REQUIRE(acts.size() == 1u);

    // 6. Duplicate peer IDs in unsanitized selection must not emit duplicate peer writes
    // (eps[0] is at 60, eps[1] is at 40 -> target 50 applies -10 delta once to {out-b})
    const std::vector<std::wstring> dup_sel = { L"{out-a}", L"{out-b}", L"{OUT-B}" };
    planner.PlanEndpointWrite(dup_sel, L"{out-a}", eps, 50, LinkedMuteOp::Unchanged, false, acts);
    SR_REQUIRE(acts.size() == 2u);
    SR_EXPECT_EQ(acts[0].id, std::wstring(L"{out-a}"));
    SR_EXPECT_EQ(acts[1].id, std::wstring(L"{out-b}"));
    SR_EXPECT_EQ(acts[1].target_pct, 30);
}

SR_TEST(SingleInstance, RejectsOversizedOrInvalidReplyPipe) {
    // Oversized >64 KiB reply must be rejected rather than truncated mid-JSON
    const std::string huge(70000u, 'a');
    SR_EXPECT_FALSE(WriteIpcReply(L"\\\\.\\pipe\\SonicRouteMini_Reply_1_1", huge));
    // Path traversal / foreign pipe prefix must be rejected
    SR_EXPECT_FALSE(WriteIpcReply(L"\\\\.\\pipe\\OtherPipe_1", "{}"));
    SR_EXPECT_FALSE(WriteIpcReply(L"\\\\.\\pipe\\SonicRouteMini_Reply_..\\evil", "{}"));
}

SR_TEST(RingLog, BoundedMaxLengthEntrySafeCopy) {
    ClearRingLog();
    const std::string long_tag(64u, 'T');
    const std::string long_msg(300u, 'M');
    Log(LogLevel::Warn, long_tag.c_str(), long_msg.c_str());

    RingLogEntry entry{};
    SR_REQUIRE_EQ(CopyRingLogEntries(&entry, 1u), 1u);
    SR_EXPECT_EQ(std::strlen(entry.tag), 14u); // RingLogSlot::tag[15] -> 14 chars + NUL
    SR_EXPECT_EQ(std::strlen(entry.msg), 155u); // RingLogSlot::msg[156] -> 155 chars + NUL
}

} // namespace

#ifdef SR_PLATFORM_TEST_STANDALONE_MAIN
int main(int argc, char** argv) {
    return sr::test::RunAllTests(argc, argv);
}
#endif
