add_library(sonicroute_platform STATIC
    include/sr_platform/win_raii.hpp
    include/sr_platform/com_ptr.hpp
    include/sr_platform/mini_json.hpp
    include/sr_platform/atomic_file.hpp
    include/sr_platform/app_paths.hpp
    include/sr_platform/config_store.hpp
    include/sr_platform/volume_link.hpp
    include/sr_platform/single_instance.hpp
    include/sr_platform/autostart.hpp
    include/sr_platform/i18n.hpp
    include/sr_platform/ring_log.hpp
    include/sr_platform/crash_dump.hpp
    src/mini_json.cpp
    src/atomic_file.cpp
    src/app_paths.cpp
    src/config_store.cpp
    src/single_instance.cpp
    src/autostart.cpp
    src/i18n.cpp
    src/ring_log.cpp
    src/crash_dump.cpp
)

target_include_directories(sonicroute_platform
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

sr_apply_common_flags(sonicroute_platform)

# Strict Zero-Graphics, Zero-AudioCore dependency boundary
target_link_libraries(sonicroute_platform
    PRIVATE
        kernel32
        advapi32
        user32
        shell32
        ole32
)
