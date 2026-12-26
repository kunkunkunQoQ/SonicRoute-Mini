# MSVC C++20 Zero-Bloat & Security Compiler/Linker Configuration
if(MSVC)
    # Remove CMake default /O2 /Ob2 from Release flags so per-target /O1 vs DSP /O2 produces zero D9025 warnings
    foreach(_flag_var CMAKE_C_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELEASE CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_RELWITHDEBINFO)
        if(DEFINED ${_flag_var})
            string(REGEX REPLACE "(^| )/O[12x]( |$)" " " ${_flag_var} "${${_flag_var}}")
            string(REGEX REPLACE "(^| )/Ob[012]( |$)" " " ${_flag_var} "${${_flag_var}}")
        endif()
    endforeach()
endif()

function(sr_apply_common_flags target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)

    target_compile_definitions(${target_name} PUBLIC
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        STRICT
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
        NTDDI_VERSION=0x0A000008
    )

    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/std:c++20>
            $<$<COMPILE_LANGUAGE:CXX>:/permissive->
            $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
            $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
            $<$<COMPILE_LANGUAGE:CXX>:/GR->
            /utf-8
            /W4
            /WX
            /sdl
            /MP
            /Gy
            /Gw
            /Zc:inline
            /GS
            /Zi
            /wd4100
            /wd4201
            /wd4324
            $<$<CONFIG:Debug>:/Od /RTC1>
            $<$<NOT:$<CONFIG:Debug>>:/O1 /Os /Ob1 /guard:cf>
        )

        # Whole program optimization ONLY when enabled (disabled for mainline static AOT .lib to avoid C1047)
        if(SR_ENABLE_LTCG)
            target_compile_options(${target_name} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:/GL>
            )
        endif()

        # Static /MT by default for zero VC++ Redist dependency and mainline NativeAOT parity
        set_property(TARGET ${target_name} PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()
endfunction()

function(sr_apply_dsp_hotpath_flags)
    # Apply /O2 /Ot /Ob2 /fp:precise to RT DSP translation units passed as ARGN
    if(MSVC)
        set_source_files_properties(${ARGN} PROPERTIES
            COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:/O2;/Ot;/Ob2>;/fp:precise"
        )
    endif()
endfunction()

function(sr_apply_exe_linker_flags target_name)
    if(MSVC)
        set(_cet_flag "")
        if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT (CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64"))
            set(_cet_flag "/CETCOMPAT")
        endif()

        target_link_options(${target_name} PRIVATE
            /SUBSYSTEM:WINDOWS
            /MANIFEST:NO
            /DYNAMICBASE
            /HIGHENTROPYVA
            /NXCOMPAT
            /DEPENDENTLOADFLAG:0x800
            /BREPRO
            /DEBUG:FULL
            /PDBALTPATH:%_PDB%
            ${_cet_flag}
            $<$<NOT:$<CONFIG:Debug>>:/OPT:REF /OPT:ICF=5 /INCREMENTAL:NO /GUARD:CF>
            $<$<NOT:$<CONFIG:Debug>>:/MAP:$<TARGET_FILE_DIR:${target_name}>/$<TARGET_FILE_BASE_NAME:${target_name}>.map>
        )

        if(SR_ENABLE_LTCG)
            target_link_options(${target_name} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:/LTCG>
            )
        endif()

        # Optional hybrid CRT: static VCRuntime + inbox Win10/11 ucrt.lib (~110 KB savings)
        if(SR_HYBRID_INBOX_UCRT)
            target_link_options(${target_name} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>
            )
            target_link_libraries(${target_name} PRIVATE
                $<$<NOT:$<CONFIG:Debug>>:ucrt.lib>
            )
        endif()

        # Strict Cold-Start Zero-D2D delay-load list
        target_link_options(${target_name} PRIVATE
            /DELAYLOAD:d2d1.dll
            /DELAYLOAD:dwrite.dll
            /DELAYLOAD:d3d11.dll
            /DELAYLOAD:dxgi.dll
            /DELAYLOAD:dcomp.dll
            /DELAYLOAD:dwmapi.dll
            /DELAYLOAD:uxtheme.dll
            /DELAYLOAD:dbghelp.dll
            /DELAYLOAD:avrt.dll
            /DELAYLOAD:mmdevapi.dll
            /DELAYLOAD:shlwapi.dll
        )
        target_link_libraries(${target_name} PRIVATE delayimp.lib)
    endif()
endfunction()
