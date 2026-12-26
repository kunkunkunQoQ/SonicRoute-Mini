add_library(sonicroute_ui STATIC
    include/sr_ui/ui_host.hpp
    shell/tray_wheel_hook.hpp
    shell/tray_wheel_hook.cpp
    shell/tray_native_menu.hpp
    shell/tray_native_menu.cpp
    shell/tray_host_window.hpp
    shell/tray_host_window.cpp
    gfx/gpu_context.hpp
    gfx/gpu_context.cpp
    gfx/backdrop_dwm.hpp
    gfx/backdrop_dwm.cpp
    gfx/panel_surface.hpp
    gfx/panel_surface.cpp
    gfx/icon_atlas.hpp
    gfx/icon_atlas.cpp
    gfx/gpu_lifecycle.hpp
    gfx/gpu_lifecycle.cpp
    views/theme_tokens.hpp
    views/theme_tokens.cpp
    views/ui_toolkit.hpp
    views/ui_toolkit.cpp
    views/panel_window_base.hpp
    views/panel_window_base.cpp
    views/popup_overlays.hpp
    views/popup_overlays.cpp
    views/quick_panel.hpp
    views/quick_panel.cpp
    views/device_volumes_panel.hpp
    views/device_volumes_panel.cpp
    views/mini_settings_panel.hpp
    views/mini_settings_panel.cpp
    ui_host.cpp
)

target_include_directories(sonicroute_ui
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_compile_definitions(sonicroute_ui
    PRIVATE
        SR_MINI_VERSION_STRING="${SR_MINI_VERSION_STRING}"
)

sr_apply_common_flags(sonicroute_ui)

# Graphics libraries (d2d1, dwrite, d3d11, dxgi, dcomp, dwmapi, uxtheme)
# are strictly delay-loaded at EXE link time by sr_apply_exe_linker_flags.
target_link_libraries(sonicroute_ui
    PUBLIC
        sonicroute_audio_core
        sonicroute_platform
    PRIVATE
        user32
        gdi32
        shell32
        ole32
        d2d1
        dwrite
        d3d11
        dxgi
        dcomp
        dwmapi
        uxtheme
)
