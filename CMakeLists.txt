cmake_minimum_required(VERSION 3.25)

project(
    glyph-scorer
    VERSION 0.1.15
    DESCRIPTION "Glyph Pool bpp9000 re-scoring engine"
    HOMEPAGE_URL "https://pool.glyphq.org"
    LANGUAGES CXX
)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(CompilerWarnings)
include(Sanitizers)
include(GNUInstallDirs)

option(GLYPH_SCORER_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(GLYPH_SCORER_ENABLE_SANITIZERS "Build with ASan/UBSan or TSan" OFF)
option(GLYPH_SCORER_BUILD_TESTS "Build the scorer test suite" ON)
option(GLYPH_SCORER_BUILD_BENCH "Build the scorer benchmarks" OFF)
option(GLYPH_SCORER_ENABLE_CUDA "Build the CUDA bpp9000 backend" OFF)
option(
    GLYPH_SCORER_REPRODUCIBLE
    "Rewrite embedded source/build paths so artifacts do not depend on the build directory"
    OFF
)

set(GLYPH_SCORER_SANITIZER
    "address,undefined"
    CACHE STRING
    "Sanitizer set for GLYPH_SCORER_ENABLE_SANITIZERS: address,undefined or thread"
)
set_property(CACHE GLYPH_SCORER_SANITIZER PROPERTY STRINGS "address,undefined" "thread")

# The Windows release DLL must be loadable on a machine that has no MinGW
# runtime installed. Static libgcc/libstdc++ keep the DLL's dependency set to
# the system DLLs (KERNEL32, msvcrt); the omitted PE timestamp makes repeated
# cross-builds of the same source byte-identical.
function(glyph_scorer_mingw_runtime target)
    if(NOT MINGW)
        return()
    endif()
    target_link_options(${target} PRIVATE -static-libgcc -static-libstdc++)
    if(GLYPH_SCORER_REPRODUCIBLE)
        target_link_options(${target} PRIVATE -Wl,--no-insert-timestamp)
    endif()
endfunction()

set(GLYPH_SCORER_GIT_SHA
    "000000000000"
    CACHE STRING
    "12-hex git commit used in the build identifier (Docker/CI pass this explicitly)"
)
if(GLYPH_SCORER_GIT_SHA STREQUAL "000000000000")
    execute_process(
        COMMAND git rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE GLYPH_SCORER_GIT_SHA_DETECTED
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GLYPH_SCORER_GIT_RESULT
    )
    if(GLYPH_SCORER_GIT_RESULT EQUAL 0 AND NOT GLYPH_SCORER_GIT_SHA_DETECTED STREQUAL "")
        set(GLYPH_SCORER_GIT_SHA "${GLYPH_SCORER_GIT_SHA_DETECTED}")
    endif()
endif()
set(GLYPH_SCORER_VERSION_STRING "${PROJECT_VERSION}+g${GLYPH_SCORER_GIT_SHA}")
message(STATUS "glyph-scorer build identifier: ${GLYPH_SCORER_VERSION_STRING}")

# The C ABI version in the public header is the single source of truth for the
# shared-library SONAME (libglyph_scorer.so.<ABI> on Linux). Read it here so a
# header bump cannot leave the SONAME behind.
file(
    STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/include/glyph/scorer/glyph_scorer.h"
    GLYPH_SCORER_ABI_DEFINE
    REGEX "^#define[ \t]+GLYPH_SCORER_ABI_VERSION[ \t]+[0-9]+u?"
)
if(NOT GLYPH_SCORER_ABI_DEFINE)
    message(FATAL_ERROR "glyph-scorer: cannot read GLYPH_SCORER_ABI_VERSION from glyph_scorer.h")
endif()
string(
    REGEX REPLACE "^#define[ \t]+GLYPH_SCORER_ABI_VERSION[ \t]+([0-9]+)u?" "\\1"
    GLYPH_SCORER_ABI_VERSION "${GLYPH_SCORER_ABI_DEFINE}"
)
message(STATUS "glyph-scorer C ABI: ${GLYPH_SCORER_ABI_VERSION}")

find_package(Threads REQUIRED)

if(GLYPH_SCORER_ENABLE_CUDA)
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
    add_library(glyph-scorer-cuda STATIC src/core/core_cuda.cu src/core/core_cuda_host.cpp)
    target_include_directories(glyph-scorer-cuda PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(glyph-scorer-cuda PUBLIC CUDA::cudart_static Threads::Threads)
    target_compile_definitions(glyph-scorer-cuda PRIVATE
        GLYPH_SCORER_ENABLE_CUDA=1
        GLYPH_SCORER_VERSION_STRING="${GLYPH_SCORER_VERSION_STRING}")
    target_compile_options(glyph-scorer-cuda PRIVATE
        $<$<COMPILE_LANGUAGE:CUDA>:--expt-relaxed-constexpr>
        $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=-fPIC>)
    set_source_files_properties(src/core/core_cuda_host.cpp PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    set_target_properties(glyph-scorer-cuda PROPERTIES
        CUDA_STANDARD 17
        CUDA_STANDARD_REQUIRED ON
        POSITION_INDEPENDENT_CODE ON)
endif()

add_library(glyph-scorer-options INTERFACE)
add_library(glyph::scorer-options ALIAS glyph-scorer-options)
target_compile_features(glyph-scorer-options INTERFACE cxx_std_20)
target_include_directories(
    glyph-scorer-options
    INTERFACE "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
              "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
)
target_compile_definitions(
    glyph-scorer-options
    INTERFACE GLYPH_SCORER_VERSION_STRING="${GLYPH_SCORER_VERSION_STRING}"
)
target_link_libraries(glyph-scorer-options INTERFACE Threads::Threads)

# Debug/source paths otherwise embed the absolute checkout and build directories,
# which makes otherwise-identical artifacts differ between build trees. GCC and
# Clang both accept -ffile-prefix-map (it covers __FILE__, debug info, and the
# DW_AT_comp_dir that the compiler records from its working directory).
if(GLYPH_SCORER_REPRODUCIBLE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        glyph-scorer-options
        INTERFACE "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=."
                  "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=."
    )
endif()

glyph_scorer_set_warnings(glyph-scorer-options INTERFACE)
if(GLYPH_SCORER_WARNINGS_AS_ERRORS)
    glyph_scorer_set_warnings_as_errors(glyph-scorer-options INTERFACE)
endif()
if(GLYPH_SCORER_ENABLE_SANITIZERS)
    glyph_scorer_enable_sanitizers(glyph-scorer-options INTERFACE)
endif()

file(
    GLOB_RECURSE GLYPH_SCORER_CORE_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cxx"
)
if(NOT GLYPH_SCORER_CORE_SOURCES)
    message(FATAL_ERROR "glyph-scorer: src/core has no sources")
endif()

# The ISA-specific translation units are added only on x86. Remove them from the
# unconditional glob first so a non-x86 build never sees -mavx flags or the
# vendored x86 headers.
list(
    REMOVE_ITEM GLYPH_SCORER_CORE_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_avx2.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_avx512.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_cuda_host.cpp"
)

set(GLYPH_SCORER_X86 FALSE)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|x86_64h)$")
    set(GLYPH_SCORER_X86 TRUE)
    list(
        APPEND GLYPH_SCORER_CORE_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_avx2.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_avx512.cpp"
    )
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_avx2.cpp"
        PROPERTIES
            COMPILE_OPTIONS "-mavx2;-mbmi;-mbmi2;-mlzcnt;-w"
            COMPILE_DEFINITIONS
                "NO_UEFI;NDEBUG;BPP9000_ADVANCE_THRESHOLD=3504;BPP9000_SOLUTION_THRESHOLD_DEFAULT=4350;BPP9000_WINDOW_WIDTH=8760;NEURAXON_SOLUTION_THRESHOLD_DEFAULT=0"
    )
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/core/core_avx512.cpp"
        PROPERTIES
            COMPILE_OPTIONS
                "-mavx512f;-mavx512cd;-mavx512bw;-mavx512vl;-mavx512dq;-mavx512vbmi;-mgfni;-mbmi;-mbmi2;-mlzcnt;-w"
            COMPILE_DEFINITIONS
                "NO_UEFI;NDEBUG;BPP9000_ADVANCE_THRESHOLD=3504;BPP9000_SOLUTION_THRESHOLD_DEFAULT=4350;BPP9000_WINDOW_WIDTH=8760;NEURAXON_SOLUTION_THRESHOLD_DEFAULT=0"
    )
endif()

add_library(glyph-scorer-core STATIC ${GLYPH_SCORER_CORE_SOURCES})
if(GLYPH_SCORER_ENABLE_CUDA)
    target_link_libraries(glyph-scorer-core PUBLIC glyph-scorer-cuda)
    target_compile_definitions(glyph-scorer-core PUBLIC GLYPH_SCORER_ENABLE_CUDA=1)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
    # GCC 10's immintrin does not expose the double-underscore BMI spelling used
    # by qubic/core; the builtin is the same instruction.
    target_compile_definitions(glyph-scorer-core PRIVATE _andn_u64=__andn_u64)
endif()
add_library(glyph::scorer-core ALIAS glyph-scorer-core)
set_target_properties(
    glyph-scorer-core
    PROPERTIES CXX_STANDARD 20
               CXX_STANDARD_REQUIRED YES
               CXX_EXTENSIONS NO
               POSITION_INDEPENDENT_CODE ON
               OUTPUT_NAME glyph-scorer-core
)
if(GLYPH_SCORER_X86)
    target_include_directories(
        glyph-scorer-core
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qubic_core/compat"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qubic_core/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qubic_core"
    )
endif()
target_link_libraries(glyph-scorer-core PUBLIC glyph-scorer-options)

# The stable C ABI shared library loaded by Bun
# (libglyph_scorer.so on Linux, libglyph_scorer.dll on Windows).
file(
    GLOB_RECURSE GLYPH_SCORER_ABI_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/abi/*.cxx"
)
if(NOT GLYPH_SCORER_ABI_SOURCES)
    message(FATAL_ERROR "glyph-scorer: src/abi has no sources")
endif()

add_library(glyph_scorer SHARED ${GLYPH_SCORER_ABI_SOURCES})
add_library(glyph::scorer-shared ALIAS glyph_scorer)
set_target_properties(
    glyph_scorer
    PROPERTIES CXX_STANDARD 20
               CXX_STANDARD_REQUIRED YES
               CXX_EXTENSIONS NO
               POSITION_INDEPENDENT_CODE ON
               OUTPUT_NAME glyph_scorer
               VERSION "${PROJECT_VERSION}"
               SOVERSION "${GLYPH_SCORER_ABI_VERSION}"
               CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON
)
target_compile_definitions(glyph_scorer PRIVATE GLYPH_SCORER_BUILDING=1)
target_link_libraries(glyph_scorer PRIVATE glyph-scorer-core)
glyph_scorer_mingw_runtime(glyph_scorer)

# HTTP/MessagePack library, used only by the service and CLI.
file(
    GLOB_RECURSE GLYPH_SCORER_HTTP_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/http/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/http/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/http/*.cxx"
)
if(GLYPH_SCORER_HTTP_SOURCES)
    add_library(glyph-scorer-http STATIC ${GLYPH_SCORER_HTTP_SOURCES})
    set_target_properties(
        glyph-scorer-http
        PROPERTIES CXX_STANDARD 20
                   CXX_STANDARD_REQUIRED YES
                   CXX_EXTENSIONS NO
                   POSITION_INDEPENDENT_CODE ON
    )
    target_link_libraries(glyph-scorer-http PUBLIC glyph::scorer-core)
    set(GLYPH_SCORER_HTTP_AVAILABLE TRUE)
else()
    set(GLYPH_SCORER_HTTP_AVAILABLE FALSE)
endif()

# Single CLI entry point: serve, score, healthcheck, task-hash, --version.
file(
    GLOB_RECURSE GLYPH_SCORER_CLI_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cxx"
)
if(GLYPH_SCORER_CLI_SOURCES)
    add_executable(glyph-scorer ${GLYPH_SCORER_CLI_SOURCES})
    target_include_directories(glyph-scorer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(glyph-scorer PRIVATE glyph::scorer-core)
    if(GLYPH_SCORER_HTTP_AVAILABLE)
        target_link_libraries(glyph-scorer PRIVATE glyph-scorer-http)
    endif()
    set_target_properties(
        glyph-scorer
        PROPERTIES CXX_STANDARD 20
                   CXX_STANDARD_REQUIRED YES
                   CXX_EXTENSIONS NO
                   OUTPUT_NAME glyph-scorer
    )
    glyph_scorer_mingw_runtime(glyph-scorer)
else()
    message(STATUS "glyph-scorer: no sources under src/cli; executable target not created")
endif()

include(CTest)
if(GLYPH_SCORER_BUILD_TESTS AND BUILD_TESTING)
    file(
        GLOB_RECURSE GLYPH_SCORER_TEST_SOURCES
        CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cxx"
    )
    if(GLYPH_SCORER_TEST_SOURCES)
        add_executable(glyph-scorer-tests ${GLYPH_SCORER_TEST_SOURCES})
        target_link_libraries(glyph-scorer-tests PRIVATE glyph::scorer-core glyph_scorer)
        if(GLYPH_SCORER_HTTP_AVAILABLE)
            target_link_libraries(glyph-scorer-tests PRIVATE glyph-scorer-http)
        endif()
        target_include_directories(glyph-scorer-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        glyph_scorer_mingw_runtime(glyph-scorer-tests)
        add_test(NAME glyph-scorer-tests COMMAND glyph-scorer-tests)
    endif()
endif()

if(GLYPH_SCORER_BUILD_BENCH)
    file(
        GLOB_RECURSE GLYPH_SCORER_BENCH_SOURCES
        CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/bench/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/bench/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/bench/*.cxx"
    )
    list(REMOVE_ITEM GLYPH_SCORER_BENCH_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/bench/cuda_batch_bench.cpp")
    if(GLYPH_SCORER_BENCH_SOURCES)
        add_executable(glyph-scorer-bench ${GLYPH_SCORER_BENCH_SOURCES})
        target_link_libraries(glyph-scorer-bench PRIVATE glyph_scorer glyph::scorer-core)
        target_include_directories(
            glyph-scorer-bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                       "${CMAKE_CURRENT_SOURCE_DIR}/tests"
        )
        set_target_properties(
            glyph-scorer-bench
            PROPERTIES CXX_STANDARD 20
                       CXX_STANDARD_REQUIRED YES
                       CXX_EXTENSIONS NO
        )
        glyph_scorer_mingw_runtime(glyph-scorer-bench)
    endif()
    if(GLYPH_SCORER_ENABLE_CUDA AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bench/cuda_batch_bench.cpp")
        add_executable(glyph-scorer-cuda-bench bench/cuda_batch_bench.cpp)
        target_link_libraries(glyph-scorer-cuda-bench PRIVATE glyph_scorer)
        target_include_directories(glyph-scorer-cuda-bench PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        set_target_properties(glyph-scorer-cuda-bench PROPERTIES
            CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
        glyph_scorer_mingw_runtime(glyph-scorer-cuda-bench)
    endif()
endif()

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
if(TARGET glyph-scorer)
    install(TARGETS glyph-scorer RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
install(
    TARGETS glyph_scorer
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)
install(
    TARGETS glyph-scorer-core
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
)

message(STATUS "glyph-scorer ${PROJECT_VERSION}: C++${CMAKE_CXX_STANDARD} compiler ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
