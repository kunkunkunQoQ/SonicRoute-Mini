cmake_minimum_required(VERSION 3.25)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Version.cmake")

project(SonicRouteMini
    VERSION ${SR_MINI_VERSION_MAJOR}.${SR_MINI_VERSION_MINOR}.${SR_MINI_VERSION_PATCH}
    LANGUAGES C CXX
)

option(SR_AUDIO_ENABLE_RT_MIRROR "Build real-time Process Loopback & SIMD multi-output forwarding inside sonicroute_audio_core" ON)
option(SR_BUILD_AUDIO_CORE_DLL "Also build SonicRoute.AudioCore.dll for mainline JIT/test P/Invoke" OFF)
option(SR_BUILD_APP "Build SonicRouteMini.exe and UI/Platform layers" ON)
option(SR_BUILD_TESTS "Build zero-dependency C++20/C11 test suite" ON)
option(SR_ENABLE_LTCG "Enable /GL and /LTCG on non-Debug builds (set OFF for mainline static AOT .lib)" ON)
option(SR_HYBRID_INBOX_UCRT "Link inbox Win10/11 ucrt.lib dynamically on SonicRouteMini.exe (~110 KB smaller)" OFF)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CompilerFlags.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/BinaryGates.cmake")

# 1. Standalone Audio Core Static Library (zero dependency on platform or ui)
add_subdirectory("libs/audio_core")

# 2. Platform + UI + Mini Executable
if(SR_BUILD_APP)
    add_subdirectory("src/platform")
    add_subdirectory("src/ui")
    add_subdirectory("src/app")
endif()

# 3. Zero-dependency Unit, RT-Alloc-Trap & C11 ABI Tests
if(SR_BUILD_TESTS)
    enable_testing()
    add_subdirectory("tests")
endif()
