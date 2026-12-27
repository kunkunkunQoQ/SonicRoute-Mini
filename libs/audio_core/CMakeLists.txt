set(SR_AUDIO_CORE_CONTROL_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/internal/com_runtime.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/policy/audio_policy_config.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/policy/policy_config.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/topology/process_identity.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/topology/audio_topology.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/control/engine_impl.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/capi/sr_audio_capi.cpp"
)

set(SR_AUDIO_CORE_DSP_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/dsp_kernels_scalar.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/dsp_kernels_sse2.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/dsp_kernels_avx2.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/dsp_dispatch.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/stereo_resampler.cpp"
)

set(SR_AUDIO_CORE_RT_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/realtime/audio_timing.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/realtime/shared_audio_buffers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/realtime/process_loopback.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/realtime/mirror_engine.cpp"
)

add_library(sonicroute_audio_core STATIC
    ${SR_AUDIO_CORE_CONTROL_SOURCES}
    ${SR_AUDIO_CORE_DSP_SOURCES}
    ${SR_AUDIO_CORE_RT_SOURCES}
)

sr_apply_common_flags(sonicroute_audio_core)

target_include_directories(sonicroute_audio_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(sonicroute_audio_core
    PUBLIC
        SR_AUDIO_ENABLE_RT_MIRROR=$<BOOL:${SR_AUDIO_ENABLE_RT_MIRROR}>
)

# Strictly headless Windows audio dependencies only (zero user32/gdi32/shell32/d2d1)
target_link_libraries(sonicroute_audio_core
    PUBLIC
        ole32
        avrt
        mmdevapi
        version
        uuid
        kernel32
)

# Apply /O2 /Ot /Ob2 /fp:precise ONLY to DSP & RT hot-path translation units
sr_apply_dsp_hotpath_flags(
    ${SR_AUDIO_CORE_DSP_SOURCES}
    "${CMAKE_CURRENT_SOURCE_DIR}/src/realtime/audio_timing.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/realtime/mirror_engine.cpp"
)

# Apply /arch:AVX2 ONLY to dsp_kernels_avx2.cpp on x64 (never on ARM64)
set(_sr_is_arm64 FALSE)
if(CMAKE_GENERATOR_PLATFORM MATCHES "ARM64|arm64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
    set(_sr_is_arm64 TRUE)
endif()

if(MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT _sr_is_arm64)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/dsp/dsp_kernels_avx2.cpp"
        APPEND PROPERTY COMPILE_OPTIONS "/arch:AVX2"
    )
endif()

if(SR_BUILD_AUDIO_CORE_DLL)
    add_library(sonicroute_audio_core_dll SHARED
        "${CMAKE_CURRENT_SOURCE_DIR}/src/capi/sr_audio_capi.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/exports/sr_audio_core.def"
    )

    set_target_properties(sonicroute_audio_core_dll PROPERTIES
        OUTPUT_NAME "SonicRoute.AudioCore"
        PREFIX ""
    )

    sr_apply_common_flags(sonicroute_audio_core_dll)

    target_include_directories(sonicroute_audio_core_dll
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )

    target_compile_definitions(sonicroute_audio_core_dll
        PRIVATE
            SR_AUDIO_ENABLE_RT_MIRROR=$<BOOL:${SR_AUDIO_ENABLE_RT_MIRROR}>
    )

    target_link_libraries(sonicroute_audio_core_dll
        PRIVATE
            sonicroute_audio_core
    )

    if(MSVC)
        set(_dll_cet_flag "")
        if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT _sr_is_arm64)
            set(_dll_cet_flag "/CETCOMPAT")
        endif()

        target_link_options(sonicroute_audio_core_dll PRIVATE
            /DYNAMICBASE
            /HIGHENTROPYVA
            /NXCOMPAT
            /DEPENDENTLOADFLAG:0x800
            /BREPRO
            /DEBUG:FULL
            /PDBALTPATH:%_PDB%
            ${_dll_cet_flag}
            $<$<NOT:$<CONFIG:Debug>>:/OPT:REF /OPT:ICF=5 /INCREMENTAL:NO /GUARD:CF>
        )

        if(SR_ENABLE_LTCG)
            target_link_options(sonicroute_audio_core_dll PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:/LTCG>
            )
        endif()
    endif()
endif()
