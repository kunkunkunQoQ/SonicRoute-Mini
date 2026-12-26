#include "sr_platform/i18n.hpp"

#include "sr_platform/win_raii.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <iterator>

namespace sr::platform {

namespace {

inline constexpr std::wstring_view kTableZhCn[] = {
    // Common
    L"SonicRoute Mini",                             // AppName
    L"确定",                                         // Ok
    L"取消",                                         // Cancel
    L"重置",                                         // Reset
    L"应用",                                         // Apply
    L"关闭",                                         // Close
    L"保存",                                         // Save
    L"复制",                                         // Copy
    L"返回",                                         // Back
    L"刷新",                                         // Refresh
    L"开启",                                         // On
    L"关闭",                                         // Off
    L"已启用",                                       // Enabled
    L"已禁用",                                       // Disabled
    L"自动",                                         // Auto
    L"无",                                           // None
    L"默认",                                         // Default
    L"系统默认",                                     // SystemDefault
    L"静音",                                         // Mute
    L"取消静音",                                     // Unmute
    L"已静音",                                       // Muted
    L"输出",                                         // Output
    L"输入",                                         // Input
    L"输出设备",                                     // Outputs
    L"输入设备",                                     // Inputs
    L"麦克风",                                       // Microphone
    L"扬声器",                                       // Speakers
    L"音量",                                         // Volume

    // Tray & Tray Context Menu
    L"SonicRoute Mini — %ls (%d%%)",                // TrayTooltipFormat
    L"SonicRoute Mini — %ls (已静音)",              // TrayTooltipMutedFormat
    L"打开快速面板",                                 // TrayMenuOpenPanel
    L"默认输出设备",                                 // TrayMenuOutputDevices
    L"默认输入设备",                                 // TrayMenuInputDevices
    L"将所有麦克风静音",                             // TrayMenuMuteAllMics
    L"取消麦克风静音",                               // TrayMenuUnmuteAllMics
    L"暂停托盘滚轮操作",                             // TrayMenuPauseTrayWheel
    L"恢复托盘滚轮操作",                             // TrayMenuResumeTrayWheel
    L"重置所有应用路由",                             // TrayMenuResetAllRoutes
    L"迷你设置",                                     // TrayMenuSettings
    L"导出诊断日志",                                 // TrayMenuExportDiagnostics
    L"退出",                                         // TrayMenuExit

    // Quick Panel
    L"SonicRoute Mini",                             // PanelTitle
    L"主音量",                                       // MasterVolume
    L"默认输出",                                     // DefaultOutput
    L"默认输入",                                     // DefaultInput
    L"应用音量",                                     // AppsSectionTitle
    L"活动应用 (%u)",                                // ActiveAppsCountFormat
    L"当前应用没有音频会话",                         // NoActiveApps
    L"系统声音",                                     // SystemSounds
    L"系统输出",                                     // FollowSystemDefault
    L"播放",                                         // RouteOutputLabel
    L"录音",                                         // RouteInputLabel
    L"记住此路由",                                   // RememberRoute
    L"恢复默认路由",                                 // ResetAppRoute
    L"重置全部路由",                                 // ResetAllRoutes
    L"无可用音频设备",                               // NoDevicesAvailable
    L"麦克风已全部静音",                             // AllMicsMuted
    L"麦克风已开启",                                 // MicsActive
    L"未检测到麦克风",                               // NoMicrophones

    // Extra Panel Navigation
    L"快捷路由",                                     // TabQuickPanel
    L"设备音量",                                     // TabDeviceVolumes
    L"设备管理",                                     // TabDeviceManage
    L"迷你设置",                                     // TabMiniSettings
    L"更多设置",                                     // ExpandExtraPanel
    L"收起面板",                                     // CollapseExtraPanel

    // Extra Panel: Device Volumes
    L"所有设备音量",                                 // DeviceVolumesTitle
    L"输出设备",                                     // OutputDevicesSection
    L"输入设备",                                     // InputDevicesSection
    L"设为默认",                                     // SetAsDefault
    L"默认",                                         // CurrentDefaultBadge
    L"通信默认",                                     // CurrentCommsBadge
    L"%u Hz · %u 声道 · %u 位",                      // DeviceFormatSummaryFormat
    L"Ctrl+点选联动",                                // DeviceLinkHint
    L"已联动 %u",                                    // DeviceLinkedCountFormat
    L"Ctrl+再选1个",                                 // DeviceLinkPickMore

    // Extra Panel: Device Manage
    L"设备显示与别名",                               // DeviceManageTitle
    L"输入自定义别名...",                            // DeviceAliasPlaceholder
    L"隐藏设备",                                     // HideDevice
    L"显示设备",                                     // ShowDevice
    L"已隐藏",                                       // DeviceHiddenBadge
    L"清除别名",                                     // ClearAlias
    L"已隐藏 %u 个设备",                             // HiddenDevicesCountFormat
    L"显示全部隐藏设备",                             // ShowAllHiddenDevices
    L"已记住的路由",                                 // SavedRoutesTitle
    L"清空已保存路由",                               // ClearSavedRoutes
    L"暂无已保存的应用路由",                         // NoSavedRoutes

    // Extra Panel: Mini Settings & Presets
    L"迷你设置",                                     // SettingsTitle
    L"外观与材质",                                   // SettingsAppearanceGroup
    L"行为与交互",                                   // SettingsBehaviorGroup
    L"系统与数据",                                   // SettingsSystemGroup
    L"界面语言",                                     // SettingLanguage
    L"跟随系统",                                     // LangAuto
    L"简体中文",                                     // LangZhCn
    L"English",                                      // LangEnUs
    L"主题模式",                                     // SettingTheme
    L"跟随系统",                                     // ThemeSystem
    L"浅色",                                         // ThemeLight
    L"深色",                                         // ThemeDark
    L"强调色",                                       // SettingAccent
    L"湛蓝",                                         // AccentBlue
    L"翠绿",                                         // AccentGreen
    L"玫红",                                         // AccentRose
    L"琥珀",                                         // AccentAmber
    L"系统强调色",                                   // AccentSystem
    L"系统",                                         // AccentSystemShort
    L"窗口材质",                                     // SettingBackdrop
    L"亚克力",                                       // BackdropAcrylic
    L"云母 (Mica)",                                  // BackdropMica
    L"纯色",                                         // BackdropSolid
    L"背景不透明度",                                 // SettingOpacity
    L"列表密度",                                     // SettingRowStyle
    L"双列",                                         // RowStyleClassic
    L"紧凑",                                         // RowStyleCompact
    L"显示实时音频电平",                             // SettingShowPeakMeter
    L"显示应用输入路由",                             // SettingShowInputRouting
    L"应用转发",                                     // SettingAppForwarding
    L"按住 Ctrl 单击或右键设备胶囊，同时转发到多个设备", // SettingAppForwardingHint
    L"显示的设备",                                   // SettingVisibleDevices
    L"勾选要在快速面板和设备音量中显示的播放设备",   // SettingVisibleDevicesHint
    L"选择设备",                                     // SettingSelectDevices
    L"已显示 %u/%u",                                 // SettingDevicesShownFormat
    L"勾选显示 · 点击名称设默认 · 点铅笔改名",       // SettingDevicesManageHint
    L"原名：%ls",                                    // OriginalNamePrefixFormat
    L"全部显示",                                     // ShowAllShort
    L"重置路由",                                     // ResetRoutesShort
    L"面板高度",                                     // SettingPanelHeight
    L"快速面板位置",                                 // SettingPanelPosition
    L"屏幕右侧",                                     // PosSmartTray
    L"自定义位置",                                   // PosCustom
    L"调整位置",                                     // PosAdjust
    L"还原位置",                                     // PosReset
    L"托盘滚轮调音",                                 // SettingTrayWheel
    L"关闭",                                         // TrayWheelOff
    L"仅托盘图标",                                   // TrayWheelIconOnly
    L"整个任务栏托盘区",                             // TrayWheelTrayArea
    L"滚轮步进",                                     // SettingVolumeStep
    L"%d%%",                                         // VolumeStepFormat
    L"%d px",                                        // PanelHeightFormat
    L"全局快捷键",                                   // SettingHotkey
    L"未设置",                                       // HotkeyNotSet
    L"请按下组合键...",                              // HotkeyPressKeys
    L"清除",                                         // HotkeyClear
    L"开机自动启动",                                 // SettingLaunchOnStartup
    L"打开配置目录",                                 // OpenDataFolder
    L"便携模式",                                     // PortableModeBadge
    L"版本 %ls",                                     // VersionFormat

    // Tooltips
    L"拖动标题栏可切换为自定义位置",                 // TooltipPinPosition
    L"点击切换静音",                                 // TooltipMuteDevice
    L"麦克风",                                       // TooltipMuteAllMics
    L"重新扫描音频设备与会话",                       // TooltipRefresh
    L"打开或收起扩展面板",                           // TooltipSettings
    L"仅在面板可见时刷新电平，关闭后零后台 CPU 占用", // TooltipPeakMeter

    // Diagnostics, Status & Error Messages
    L"设备正被独占模式占用",                         // DiagExclusiveUse
    L"受保护进程已回退兼容模式",                     // DiagProtectedProcess
    L"捕获静音或受 DRM 保护",                        // DiagLoopbackSilent
    L"低延迟周期已降级为标准周期",                   // DiagShortPeriodDegraded
    L"音频引擎初始化失败",                           // ErrAudioEngineInit
    L"切换应用音频设备失败",                         // ErrRouteFailed
    L"切换系统默认设备失败",                         // ErrSetDefaultFailed
    L"目标音频设备不可用或已拔出",                   // ErrDeviceNotFound
    L"该会话不支持独立路由",                         // ErrNotRoutable
    L"快捷键已被其他程序占用",                       // ErrHotkeyConflict
    L"无法更新开机自启动注册表项",                   // ErrAutostartFailed
    L"已从备份恢复配置",                            // ErrConfigCorruptBackup
    L"无法读取原配置，已暂停保存以保护数据",        // ErrConfigCorruptLatch
    L"诊断日志已导出",                               // StatusLogsExported
    L"已重置所有应用路由",                           // StatusRoutesReset
    L"未能重置全部路由，已保留已保存的设置",         // ErrResetRoutes
    L"部分关联进程未能切换音频设备",                 // ErrRoutePartial
};

inline constexpr std::wstring_view kTableEnUs[] = {
    // Common
    L"SonicRoute Mini",                              // AppName
    L"OK",                                           // Ok
    L"Cancel",                                       // Cancel
    L"Reset",                                        // Reset
    L"Apply",                                        // Apply
    L"Close",                                        // Close
    L"Save",                                         // Save
    L"Copy",                                         // Copy
    L"Back",                                         // Back
    L"Refresh",                                      // Refresh
    L"On",                                           // On
    L"Off",                                          // Off
    L"Enabled",                                      // Enabled
    L"Disabled",                                     // Disabled
    L"Auto",                                         // Auto
    L"None",                                         // None
    L"Default",                                      // Default
    L"System Default",                               // SystemDefault
    L"Mute",                                         // Mute
    L"Unmute",                                       // Unmute
    L"Muted",                                        // Muted
    L"Output",                                       // Output
    L"Input",                                        // Input
    L"Outputs",                                      // Outputs
    L"Inputs",                                       // Inputs
    L"Microphone",                                   // Microphone
    L"Speakers",                                     // Speakers
    L"Volume",                                       // Volume

    // Tray & Tray Context Menu
    L"SonicRoute Mini — %ls (%d%%)",                 // TrayTooltipFormat
    L"SonicRoute Mini — %ls (Muted)",                // TrayTooltipMutedFormat
    L"Open quick panel",                             // TrayMenuOpenPanel
    L"Default Output Device",                        // TrayMenuOutputDevices
    L"Default Input Device",                         // TrayMenuInputDevices
    L"Mute all microphones",                         // TrayMenuMuteAllMics
    L"Unmute all microphones",                       // TrayMenuUnmuteAllMics
    L"Pause Tray Wheel Volume",                      // TrayMenuPauseTrayWheel
    L"Resume Tray Wheel Volume",                     // TrayMenuResumeTrayWheel
    L"Reset All App Routes",                         // TrayMenuResetAllRoutes
    L"Mini Settings",                                // TrayMenuSettings
    L"Export Diagnostics",                           // TrayMenuExportDiagnostics
    L"Exit",                                         // TrayMenuExit

    // Quick Panel
    L"SonicRoute Mini",                              // PanelTitle
    L"Master Volume",                                // MasterVolume
    L"Default Output",                               // DefaultOutput
    L"Default Input",                                // DefaultInput
    L"App volumes",                                  // AppsSectionTitle
    L"Active Apps (%u)",                             // ActiveAppsCountFormat
    L"No audio session for the current app",         // NoActiveApps
    L"System Sounds",                                // SystemSounds
    L"System output",                                // FollowSystemDefault
    L"Output",                                       // RouteOutputLabel
    L"Input",                                        // RouteInputLabel
    L"Remember Route",                               // RememberRoute
    L"Reset Route",                                  // ResetAppRoute
    L"Reset All Routes",                             // ResetAllRoutes
    L"No audio devices available",                   // NoDevicesAvailable
    L"All Mics Muted",                               // AllMicsMuted
    L"Mics Active",                                  // MicsActive
    L"No Microphones",                               // NoMicrophones

    // Extra Panel Navigation
    L"Quick Route",                                  // TabQuickPanel
    L"Device Volumes",                               // TabDeviceVolumes
    L"Devices",                                      // TabDeviceManage
    L"Settings",                                     // TabMiniSettings
    L"More",                                         // ExpandExtraPanel
    L"Collapse",                                     // CollapseExtraPanel

    // Extra Panel: Device Volumes
    L"All Device Volumes",                           // DeviceVolumesTitle
    L"Output Devices",                               // OutputDevicesSection
    L"Input Devices",                                // InputDevicesSection
    L"Set Default",                                  // SetAsDefault
    L"Default",                                      // CurrentDefaultBadge
    L"Comms",                                        // CurrentCommsBadge
    L"%u Hz · %u ch · %u-bit",                       // DeviceFormatSummaryFormat
    L"Ctrl+click to link",                           // DeviceLinkHint
    L"Linked %u",                                    // DeviceLinkedCountFormat
    L"Ctrl+click 1 more",                            // DeviceLinkPickMore

    // Extra Panel: Device Manage
    L"Device Visibility & Aliases",                  // DeviceManageTitle
    L"Custom alias...",                              // DeviceAliasPlaceholder
    L"Hide",                                         // HideDevice
    L"Show",                                         // ShowDevice
    L"Hidden",                                       // DeviceHiddenBadge
    L"Clear Alias",                                  // ClearAlias
    L"%u hidden",                                    // HiddenDevicesCountFormat
    L"Show All Hidden",                              // ShowAllHiddenDevices
    L"Saved Routes",                                 // SavedRoutesTitle
    L"Clear Saved Routes",                           // ClearSavedRoutes
    L"No saved app routes",                          // NoSavedRoutes

    // Extra Panel: Mini Settings & Presets
    L"Mini Settings",                                // SettingsTitle
    L"Appearance & Material",                        // SettingsAppearanceGroup
    L"Behavior & Controls",                          // SettingsBehaviorGroup
    L"System & Data",                                // SettingsSystemGroup
    L"Language",                                     // SettingLanguage
    L"Auto (System)",                                // LangAuto
    L"简体中文",                                     // LangZhCn
    L"English",                                      // LangEnUs
    L"Theme",                                        // SettingTheme
    L"System",                                       // ThemeSystem
    L"Light",                                        // ThemeLight
    L"Dark",                                         // ThemeDark
    L"Accent Color",                                 // SettingAccent
    L"Blue",                                         // AccentBlue
    L"Green",                                        // AccentGreen
    L"Rose",                                         // AccentRose
    L"Amber",                                        // AccentAmber
    L"System Accent",                                // AccentSystem
    L"System",                                       // AccentSystemShort
    L"Backdrop",                                     // SettingBackdrop
    L"Acrylic",                                      // BackdropAcrylic
    L"Mica",                                         // BackdropMica
    L"Solid",                                        // BackdropSolid
    L"Background opacity",                           // SettingOpacity
    L"Row Style",                                    // SettingRowStyle
    L"Two-Row",                                      // RowStyleClassic
    L"Compact",                                      // RowStyleCompact
    L"Show peak meters",                             // SettingShowPeakMeter
    L"Show App Input Routing",                       // SettingShowInputRouting
    L"App forwarding",                               // SettingAppForwarding
    L"Ctrl+Click or Right-Click device pills to forward to multiple outputs", // SettingAppForwardingHint
    L"Visible devices",                              // SettingVisibleDevices
    L"Check playback devices to show in Quick Panel and Device Volumes", // SettingVisibleDevicesHint
    L"Select devices",                               // SettingSelectDevices
    L"%u/%u shown",                                  // SettingDevicesShownFormat
    L"Check to show · Click name for default · Edit to rename", // SettingDevicesManageHint
    L"Original: %ls",                                // OriginalNamePrefixFormat
    L"Show all",                                     // ShowAllShort
    L"Reset routes",                                 // ResetRoutesShort
    L"Panel Height",                                 // SettingPanelHeight
    L"Quick panel position",                         // SettingPanelPosition
    L"Screen right",                                 // PosSmartTray
    L"Custom position",                              // PosCustom
    L"Adjust position",                              // PosAdjust
    L"Reset position",                               // PosReset
    L"Tray Wheel Volume",                            // SettingTrayWheel
    L"Off",                                          // TrayWheelOff
    L"Tray Icon Only",                               // TrayWheelIconOnly
    L"Taskbar Tray Area",                            // TrayWheelTrayArea
    L"Volume Step",                                  // SettingVolumeStep
    L"%d%%",                                         // VolumeStepFormat
    L"%d px",                                        // PanelHeightFormat
    L"Global Hotkey",                                // SettingHotkey
    L"Not Set",                                      // HotkeyNotSet
    L"Press shortcut...",                            // HotkeyPressKeys
    L"Clear",                                        // HotkeyClear
    L"Launch on Startup",                            // SettingLaunchOnStartup
    L"Open Data Folder",                             // OpenDataFolder
    L"Portable",                                     // PortableModeBadge
    L"Version %ls",                                  // VersionFormat

    // Tooltips
    L"Drag header to switch to custom position",     // TooltipPinPosition
    L"Click to toggle mute",                         // TooltipMuteDevice
    L"Microphone",                                   // TooltipMuteAllMics
    L"Rescan audio devices and sessions",            // TooltipRefresh
    L"Toggle extra settings panel",                  // TooltipSettings
    L"Meters update only while visible; zero idle CPU", // TooltipPeakMeter

    // Diagnostics, Status & Error Messages
    L"Device is in exclusive mode",                  // DiagExclusiveUse
    L"Protected process fallback active",            // DiagProtectedProcess
    L"Loopback silent or DRM-protected",             // DiagLoopbackSilent
    L"Low-latency period degraded to default",       // DiagShortPeriodDegraded
    L"Failed to initialize audio engine",            // ErrAudioEngineInit
    L"Failed to route application audio",            // ErrRouteFailed
    L"Failed to switch default audio device",        // ErrSetDefaultFailed
    L"Target audio device not found",                // ErrDeviceNotFound
    L"This session cannot be routed individually",   // ErrNotRoutable
    L"Hotkey is already registered by another app",  // ErrHotkeyConflict
    L"Failed to update startup registry entry",      // ErrAutostartFailed
    L"Settings restored from backup",               // ErrConfigCorruptBackup
    L"Cannot read settings. Saving is paused to protect your data.", // ErrConfigCorruptLatch
    L"Diagnostic log exported",                      // StatusLogsExported
    L"All app routes reset",                         // StatusRoutesReset
    L"Reset incomplete. Saved routes kept.",         // ErrResetRoutes
    L"Some related processes could not switch devices.", // ErrRoutePartial
};

constexpr bool VerifyTableNonEmpty(const std::wstring_view* table, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        if (table[i].empty()) return false;
    }
    return true;
}

static_assert(std::size(kTableZhCn) == static_cast<size_t>(StrId::Count),
              "kTableZhCn size must match StrId::Count");
static_assert(std::size(kTableEnUs) == static_cast<size_t>(StrId::Count),
              "kTableEnUs size must match StrId::Count");
static_assert(VerifyTableNonEmpty(kTableZhCn, std::size(kTableZhCn)),
              "kTableZhCn contains an empty string");
static_assert(VerifyTableNonEmpty(kTableEnUs, std::size(kTableEnUs)),
              "kTableEnUs contains an empty string");

Language DetectSystemLanguage() noexcept {
    const LANGID lang_id = ::GetUserDefaultUILanguage();
    return PRIMARYLANGID(lang_id) == LANG_CHINESE ? Language::ZhCn : Language::EnUs;
}

std::atomic<uint8_t> g_active_language{static_cast<uint8_t>(Language::EnUs)};
std::atomic<bool>    g_language_initialized{false};

Language EnsureInitialized() noexcept {
    if (!g_language_initialized.load(std::memory_order_acquire)) {
        const Language detected = DetectSystemLanguage();
        bool expected = false;
        if (g_language_initialized.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            g_active_language.store(static_cast<uint8_t>(detected), std::memory_order_release);
        }
    }
    return static_cast<Language>(g_active_language.load(std::memory_order_acquire));
}

} // namespace

Language SetLanguage(std::string_view lang) noexcept {
    Language resolved = Language::EnUs;
    if (lang.empty()) {
        resolved = DetectSystemLanguage();
    } else if (lang.size() >= 2 &&
               (lang[0] == 'z' || lang[0] == 'Z') &&
               (lang[1] == 'h' || lang[1] == 'H')) {
        resolved = Language::ZhCn;
    } else if (lang.size() >= 2 &&
               (lang[0] == 'e' || lang[0] == 'E') &&
               (lang[1] == 'n' || lang[1] == 'N')) {
        resolved = Language::EnUs;
    } else {
        resolved = DetectSystemLanguage();
    }

    g_active_language.store(static_cast<uint8_t>(resolved), std::memory_order_release);
    g_language_initialized.store(true, std::memory_order_release);
    return resolved;
}

Language GetActiveLanguage() noexcept {
    return EnsureInitialized();
}

std::string_view GetActiveLanguageTag() noexcept {
    return GetActiveLanguage() == Language::ZhCn ? "zh-CN" : "en-US";
}

std::wstring_view TrFor(Language lang, StrId id) noexcept {
    const size_t idx = static_cast<size_t>(id);
    if (idx >= static_cast<size_t>(StrId::Count)) {
        return {};
    }
    return lang == Language::ZhCn ? kTableZhCn[idx] : kTableEnUs[idx];
}

std::wstring_view Tr(StrId id) noexcept {
    return TrFor(EnsureInitialized(), id);
}

size_t FormatStr(wchar_t* out, size_t cap, StrId id, ...) noexcept {
    if (out == nullptr || cap == 0) {
        return 0;
    }
    out[0] = L'\0';

    const std::wstring_view fmt = Tr(id);
    if (fmt.empty()) {
        return 0;
    }

    va_list args;
    va_start(args, id);
    const int n = _vsnwprintf_s(out, cap, _TRUNCATE, fmt.data(), args);
    va_end(args);

    if (n >= 0) {
        return static_cast<size_t>(n);
    }
    out[cap - 1] = L'\0';
    return wcsnlen(out, cap);
}

} // namespace sr::platform
