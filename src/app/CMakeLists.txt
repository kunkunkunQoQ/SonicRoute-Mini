file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/resources/SonicRouteMini.ico" SR_MINI_ICO_PATH)
file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest" SR_MINI_MANIFEST_PATH)

set(SR_MINI_RC_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/SonicRouteMini.rc")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/SonicRouteMini.rc.in"
    "${SR_MINI_RC_OUTPUT}"
    @ONLY
)
set_source_files_properties("${SR_MINI_RC_OUTPUT}" PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/SonicRouteMini.ico;${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest"
)

add_executable(SonicRouteMini WIN32
    main.cpp
    "${SR_MINI_RC_OUTPUT}"
)

target_compile_definitions(SonicRouteMini
    PRIVATE
        SR_MINI_VERSION_STRING="${SR_MINI_VERSION_STRING}"
)

sr_apply_common_flags(SonicRouteMini)

target_link_libraries(SonicRouteMini
    PRIVATE
        sonicroute_ui
        sonicroute_platform
        sonicroute_audio_core
        user32
        shell32
        ole32
)

sr_apply_exe_linker_flags(SonicRouteMini)
sr_add_size_gate(SonicRouteMini)
