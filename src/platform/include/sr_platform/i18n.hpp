#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sr::platform {

enum class Language : uint8_t {
    ZhCn = 0,
    EnUs = 1,
};

enum class StrId : uint16_t {
    // Common
    AppName = 0,
    Ok,
    Cancel,
    Reset,
    Apply,
    Close,
    Save,
    Copy,
    Back,
    Refresh,
    On,
    Off,
    Enabled,
    Disabled,
    Auto,
    None,
    Default,
    SystemDefault,
    Mute,
    Unmute,
    Muted,
    Output,
    Input,
    Outputs,
    Inputs,
    Microphone,
    Speakers,
    Volume,

    // Tray & Tray Context Menu
    TrayTooltipFormat,         // L"SonicRoute Mini — %ls (%d%%)"
    TrayTooltipMutedFormat,    // L"SonicRoute Mini — %ls (静音)" / "(Muted)"
    TrayMenuOpenPanel,
    TrayMenuOutputDevices,
    TrayMenuInputDevices,
    TrayMenuMuteAllMics,
    TrayMenuUnmuteAllMics,
    TrayMenuPauseTrayWheel,
    TrayMenuResumeTrayWheel,
    TrayMenuResetAllRoutes,
    TrayMenuSettings,
    TrayMenuExportDiagnostics,
    TrayMenuExit,

    // Quick Panel
    PanelTitle,
    MasterVolume,
    DefaultOutput,
    DefaultInput,
    AppsSectionTitle,
    ActiveAppsCountFormat,     // L"活动应用 (%u)" / L"Active Apps (%u)"
    NoActiveApps,
    SystemSounds,
    FollowSystemDefault,
    RouteOutputLabel,
    RouteInputLabel,
    RememberRoute,
    ResetAppRoute,
    ResetAllRoutes,
    NoDevicesAvailable,
    AllMicsMuted,
    MicsActive,
    NoMicrophones,

    // Extra Panel Navigation
    TabQuickPanel,
    TabDeviceVolumes,
    TabDeviceManage,
    TabMiniSettings,
    ExpandExtraPanel,
    CollapseExtraPanel,

    // Extra Panel: Device Volumes
    DeviceVolumesTitle,
    OutputDevicesSection,
    InputDevicesSection,
    SetAsDefault,
    CurrentDefaultBadge,
    CurrentCommsBadge,
    DeviceFormatSummaryFormat, // L"%u Hz · %u 声道 · %u 位" / L"%u Hz · %u ch · %u-bit"
    DeviceLinkHint,            // L"Ctrl+点选联动" / L"Ctrl+click to link"
    DeviceLinkedCountFormat,   // L"已联动 %u" / L"Linked %u"
    DeviceLinkPickMore,        // L"Ctrl+再选1个" / L"Ctrl+click 1 more"

    // Extra Panel: Device Manage
    DeviceManageTitle,
    DeviceAliasPlaceholder,
    HideDevice,
    ShowDevice,
    DeviceHiddenBadge,
    ClearAlias,
    HiddenDevicesCountFormat,  // L"已隐藏 %u 个设备" / L"%u hidden"
    ShowAllHiddenDevices,
    SavedRoutesTitle,
    ClearSavedRoutes,
    NoSavedRoutes,

    // Extra Panel: Mini Settings & Presets
    SettingsTitle,
    SettingsAppearanceGroup,
    SettingsBehaviorGroup,
    SettingsSystemGroup,
    SettingLanguage,
    LangAuto,
    LangZhCn,
    LangEnUs,
    SettingTheme,
    ThemeSystem,
    ThemeLight,
    ThemeDark,
    SettingAccent,
    AccentBlue,
    AccentGreen,
    AccentRose,
    AccentAmber,
    AccentSystem,
    AccentSystemShort,
    SettingBackdrop,
    BackdropAcrylic,
    BackdropMica,
    BackdropSolid,
    SettingOpacity,
    SettingRowStyle,
    RowStyleClassic,
    RowStyleCompact,
    SettingShowPeakMeter,
    SettingShowInputRouting,
    SettingAppForwarding,
    SettingAppForwardingHint,
    SettingVisibleDevices,
    SettingVisibleDevicesHint,
    SettingSelectDevices,
    SettingDevicesShownFormat,   // L"已显示 %u/%u" / L"%u/%u shown"
    SettingDevicesManageHint,
    OriginalNamePrefixFormat,    // L"原名：%ls" / L"Original: %ls"
    ShowAllShort,
    ResetRoutesShort,
    SettingPanelHeight,
    SettingPanelPosition,
    PosSmartTray,
    PosCustom,
    PosAdjust,
    PosReset,
    SettingTrayWheel,
    TrayWheelOff,
    TrayWheelIconOnly,
    TrayWheelTrayArea,
    SettingVolumeStep,
    VolumeStepFormat,          // L"%d%%"
    PanelHeightFormat,         // L"%d px"
    SettingHotkey,
    HotkeyNotSet,
    HotkeyPressKeys,
    HotkeyClear,
    SettingLaunchOnStartup,
    OpenDataFolder,
    PortableModeBadge,
    VersionFormat,             // L"版本 %ls" / L"Version %ls"

    // Tooltips
    TooltipPinPosition,
    TooltipMuteDevice,
    TooltipMuteAllMics,
    TooltipRefresh,
    TooltipSettings,
    TooltipPeakMeter,

    // Diagnostics, Status & Error Messages
    DiagExclusiveUse,
    DiagProtectedProcess,
    DiagLoopbackSilent,
    DiagShortPeriodDegraded,
    ErrAudioEngineInit,
    ErrRouteFailed,
    ErrSetDefaultFailed,
    ErrDeviceNotFound,
    ErrNotRoutable,
    ErrHotkeyConflict,
    ErrAutostartFailed,
    ErrConfigCorruptBackup,
    ErrConfigCorruptLatch,
    StatusLogsExported,
    StatusRoutesReset,
    ErrResetRoutes,
    ErrRoutePartial,

    Count
};

// Sets active UI language: "zh-CN" ("zh"*), "en-US" ("en"*), or "" to auto-detect via GetUserDefaultUILanguage().
Language SetLanguage(std::string_view lang) noexcept;
[[nodiscard]] Language GetActiveLanguage() noexcept;
[[nodiscard]] std::string_view GetActiveLanguageTag() noexcept;

[[nodiscard]] std::wstring_view Tr(StrId id) noexcept;
[[nodiscard]] std::wstring_view TrFor(Language lang, StrId id) noexcept;

// Stack-only formatted string output using _vsnwprintf_s (zero <format>, zero heap alloc).
// Returns number of wchar_t written excluding null terminator.
size_t FormatStr(wchar_t* out, size_t cap, StrId id, ...) noexcept;

} // namespace sr::platform
