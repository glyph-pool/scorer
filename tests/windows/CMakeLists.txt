cmake_minimum_required(VERSION 3.25)

project(
    glyph-scorer-windows-abi
    VERSION 1.0.0
    DESCRIPTION "Windows ABI smoke test for glyph_scorer.dll"
    LANGUAGES CXX
)

# Standalone harness for the Windows shared library. It does not link the
# import library: the executable loads the DLL from an explicit path at
# runtime, exactly like bun:ffi. That lets it verify a downloaded or packaged
# artifact, not just a sibling build tree.
#
# It can also be pulled into the scorer build after the glyph_scorer target
# exists:
#
#   add_subdirectory(tests/windows)
#
# See docs/WINDOWS.md for the exact Windows, MinGW, and cross-compile commands.

if(NOT WIN32)
    message(
        FATAL_ERROR
            "glyph-scorer-windows-abi targets Windows. Build it on a Windows host, "
            "or cross-compile with -DCMAKE_SYSTEM_NAME=Windows and a MinGW toolchain."
    )
endif()

if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|x86_64h)$")
    message(
        FATAL_ERROR
            "glyph-scorer Windows ABI is x86-64 only (CMAKE_SYSTEM_PROCESSOR="
            "'${CMAKE_SYSTEM_PROCESSOR}')"
    )
endif()

set(
    GLYPH_SCORER_DLL
    ""
    CACHE FILEPATH
    "Path to libglyph_scorer.dll; required for a standalone (non-add_subdirectory) build"
)
option(
    GLYPH_SCORER_WINDOWS_ABI_WERROR
    "Treat warnings in the Windows ABI harness as errors"
    OFF
)

# The .c++ extension is deliberate: the scorer's recursive tests/*.cpp glob
# must not compile this Windows-only file into the native test binary.
add_executable(glyph-scorer-windows-abi abi_smoke.c++)
target_compile_features(glyph-scorer-windows-abi PRIVATE cxx_std_20)
target_include_directories(
    glyph-scorer-windows-abi PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
)
# CommandLineToArgvW reads the UTF-16 command line so non-ASCII DLL paths work.
target_link_libraries(glyph-scorer-windows-abi PRIVATE shell32)

# The provider fixture is included by relative path from abi_smoke.c++. Do not
# add the native test directory to the include path here: the harness must only
# depend on the public header plus that one read-only fixture header.
if(MSVC)
    target_compile_options(glyph-scorer-windows-abi PRIVATE /W4 /permissive- /utf-8 /EHsc)
    if(GLYPH_SCORER_WINDOWS_ABI_WERROR)
        target_compile_options(glyph-scorer-windows-abi PRIVATE /WX)
    endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(glyph-scorer-windows-abi PRIVATE -Wall -Wextra -Wpedantic)
    if(GLYPH_SCORER_WINDOWS_ABI_WERROR)
        target_compile_options(glyph-scorer-windows-abi PRIVATE -Werror)
    endif()
endif()

if(COMMAND glyph_scorer_set_warnings)
    glyph_scorer_set_warnings(glyph-scorer-windows-abi PRIVATE)
endif()

# Keep the harness runnable on a stock Windows host (and from a plain cmd.exe,
# where the MinGW bin directory is not on PATH). Only KERNEL32/msvcrt remain.
if(MINGW)
    target_link_options(
        glyph-scorer-windows-abi PRIVATE -static-libgcc -static-libstdc++
    )
endif()

include(CTest)
if(BUILD_TESTING)
    if(CMAKE_CROSSCOMPILING)
        # A cross build can prove the harness compiles and links, but its PE
        # cannot execute on the build host. The test is registered only for a
        # native Windows build so ctest never reports a false failure.
        message(
            STATUS
                "glyph-scorer-windows-abi: cross-compiling, executable built "
                "without a ctest entry; run it on Windows"
        )
    else()
        if(TARGET glyph_scorer)
            set(_glyph_scorer_dll "$<TARGET_FILE:glyph_scorer>")
        elseif(GLYPH_SCORER_DLL)
            set(_glyph_scorer_dll "${GLYPH_SCORER_DLL}")
        else()
            message(
                FATAL_ERROR
                    "Set -DGLYPH_SCORER_DLL=<path to libglyph_scorer.dll>, or add "
                    "this directory from the scorer build so the glyph_scorer "
                    "target supplies its path."
            )
        endif()
        add_test(
            NAME glyph-scorer-windows-abi
            COMMAND glyph-scorer-windows-abi "${_glyph_scorer_dll}"
        )
        # The harness derives two 512 MiB epoch pools (one at a time) and runs
        # four deterministic walks; 10 minutes is generous for a debug host.
        set_tests_properties(glyph-scorer-windows-abi PROPERTIES TIMEOUT 600)
    endif()
endif()
