add_executable(sr_tests
    "${CMAKE_CURRENT_SOURCE_DIR}/test_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/rt_alloc_hook.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_dsp_parity.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_ring_and_rt.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_mirror_hotplug.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_audio_control.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_capi_c11.c"
)

if(TARGET sonicroute_platform)
    target_sources(sr_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/test_platform_config.cpp"
    )
    target_link_libraries(sr_tests PRIVATE sonicroute_platform)
endif()

if(TARGET sonicroute_ui)
    target_sources(sr_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/test_ui_lifecycle.cpp")
    target_include_directories(sr_tests PRIVATE "${CMAKE_SOURCE_DIR}/src/ui")
    target_link_libraries(sr_tests PRIVATE sonicroute_ui)
endif()

sr_apply_common_flags(sr_tests)

# Compile test_capi_c11.c strictly as pure C11 (/TC /std:c11)
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/test_capi_c11.c" PROPERTIES
    LANGUAGE C
)
if(MSVC)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/test_capi_c11.c"
        APPEND PROPERTY COMPILE_OPTIONS "/TC" "/std:c11"
    )
endif()

target_include_directories(sr_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/libs/audio_core/src"
)

target_link_libraries(sr_tests
    PRIVATE
        sonicroute_audio_core
)

if(MSVC)
    target_link_options(sr_tests PRIVATE
        /SUBSYSTEM:CONSOLE
        /DEBUG:FULL
    )
    if(SR_ENABLE_LTCG)
        target_link_options(sr_tests PRIVATE
            $<$<NOT:$<CONFIG:Debug>>:/LTCG>
        )
    endif()
endif()

add_test(NAME sr_tests COMMAND sr_tests)
