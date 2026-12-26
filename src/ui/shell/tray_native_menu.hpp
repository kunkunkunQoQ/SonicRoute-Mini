#pragma once

#include "sr_audio/types.hpp"
#include "sr_platform/config_store.hpp"
#include "sr_platform/win_raii.hpp"

namespace sr::ui {

struct TrayMenuCallbacks {
    void (*on_toggle_quick_panel)(void* ctx)                                                        = nullptr;
    void (*on_open_extra_panel)(void* ctx)                                                          = nullptr;
    void (*on_set_app_mute)(void* ctx, uint32_t pid, sr::audio::MuteOp op)                          = nullptr;
    void (*on_set_app_volume)(void* ctx, uint32_t pid, float scalar)                                = nullptr;
    void (*on_set_app_route)(void* ctx, uint32_t pid, const wchar_t* ep_id, const wchar_t* app_key) = nullptr;
    void (*on_set_default_render)(void* ctx, const wchar_t* ep_id)                                  = nullptr;
    void (*on_toggle_mute_all_mics)(void* ctx)                                                      = nullptr;
    void (*on_reset_all_routes)(void* ctx)                                                          = nullptr;
    void (*on_export_diagnostics)(void* ctx)                                                        = nullptr;
    void (*on_exit)(void* ctx)                                                                      = nullptr;
};

// Displays native Win32 popup menu synchronously from cached audio snapshot + config.
// ZERO COM audio calls, ZERO Direct2D/D3D/DXGI/DWrite/DComp usage.
void ShowTrayNativeMenu(
    HWND                           owner_hwnd,
    POINT                          anchor_pt,
    bool                           quick_panel_open,
    uint32_t                       preferred_fg_pid,
    const sr::audio::AudioSnapshot* snap,
    const sr::platform::MiniConfig& cfg,
    const TrayMenuCallbacks&       cb,
    void*                          ctx);

} // namespace sr::ui
