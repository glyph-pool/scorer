cmake_minimum_required(VERSION 3.25)

project(
    glyph-scorer
    VERSION 0.1.0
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
option(GLYPH_SCORER_BUILD_TESTS "Build the scorer test suite when tests/ has sources" ON)
option(GLYPH_SCORER_BUILD_BENCH "Build the scorer benchmarks when bench/ has sources" OFF)

set(GLYPH_SCORER_SANITIZER
    "address,undefined"
    CACHE STRING
    "Sanitizer set for GLYPH_SCORER_ENABLE_SANITIZERS: address,undefined or thread"
)
set_property(CACHE GLYPH_SCORER_SANITIZER PROPERTY STRINGS "address,undefined" "thread")

find_package(Threads REQUIRED)

# Common compile settings and include path. Nothing in this target is installed on its own;
# concrete libraries and executables below carry it.
add_library(glyph-scorer-options INTERFACE)
add_library(glyph::scorer-options ALIAS glyph-scorer-options)
target_compile_features(glyph-scorer-options INTERFACE cxx_std_20)
target_include_directories(
    glyph-scorer-options
    INTERFACE "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
              "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
)
target_link_libraries(glyph-scorer-options INTERFACE Threads::Threads)

glyph_scorer_set_warnings(glyph-scorer-options INTERFACE)
if(GLYPH_SCORER_WARNINGS_AS_ERRORS)
    glyph_scorer_set_warnings_as_errors(glyph-scorer-options INTERFACE)
endif()

if(GLYPH_SCORER_ENABLE_SANITIZERS)
    glyph_scorer_enable_sanitizers(glyph-scorer-options INTERFACE)
endif()

set(GLYPH_SCORER_CORE_SOURCES "")
file(
    GLOB_RECURSE GLYPH_SCORER_CORE_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cxx"
)

if(GLYPH_SCORER_CORE_SOURCES)
    add_library(glyph-scorer-core STATIC ${GLYPH_SCORER_CORE_SOURCES})
    set_target_properties(
        glyph-scorer-core
        PROPERTIES CXX_STANDARD 20
                   CXX_STANDARD_REQUIRED YES
                   CXX_EXTENSIONS NO
                   POSITION_INDEPENDENT_CODE ON
                   OUTPUT_NAME glyph-scorer-core
    )
    target_link_libraries(glyph-scorer-core PUBLIC glyph-scorer-options)
    set(GLYPH_SCORER_CORE_IS_INTERFACE FALSE)
else()
    # The scaffold intentionally ships no scoring code yet. Keeping the canonical target name
    # available lets consumers and CI configure before the first translation unit lands.
    add_library(glyph-scorer-core INTERFACE)
    target_link_libraries(glyph-scorer-core INTERFACE glyph-scorer-options)
    set(GLYPH_SCORER_CORE_IS_INTERFACE TRUE)
    message(STATUS "glyph-scorer: no sources under src/core; glyph-scorer-core is an interface target")
endif()
add_library(glyph::scorer-core ALIAS glyph-scorer-core)

# HTTP building blocks: request decoding, routing, response encoding. These are library
# sources, not a second entry point; the single glyph-scorer executable serves both the
# HTTP service and the stdio sidecar.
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
    message(STATUS "glyph-scorer: no sources under src/http; HTTP library target not created")
endif()

# Single CLI entry point. `glyph-scorer serve` runs the HTTP service; `glyph-scorer score
# --stdio` runs the miner sidecar. src/cli owns main().
file(
    GLOB_RECURSE GLYPH_SCORER_CLI_SOURCES
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/*.cxx"
)
if(GLYPH_SCORER_CLI_SOURCES)
    add_executable(glyph-scorer ${GLYPH_SCORER_CLI_SOURCES})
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
        target_link_libraries(glyph-scorer-tests PRIVATE glyph::scorer-core)
        add_test(NAME glyph-scorer-tests COMMAND glyph-scorer-tests)
    else()
        message(STATUS "glyph-scorer: no sources under tests/; test target not created")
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
    if(GLYPH_SCORER_BENCH_SOURCES)
        add_executable(glyph-scorer-bench ${GLYPH_SCORER_BENCH_SOURCES})
        target_link_libraries(glyph-scorer-bench PRIVATE glyph::scorer-core)
        set_target_properties(
            glyph-scorer-bench
            PROPERTIES CXX_STANDARD 20
                       CXX_STANDARD_REQUIRED YES
                       CXX_EXTENSIONS NO
        )
    else()
        message(STATUS "glyph-scorer: no sources under bench/; benchmark target not created")
    endif()
endif()

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
if(TARGET glyph-scorer)
    install(TARGETS glyph-scorer RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
if(NOT GLYPH_SCORER_CORE_IS_INTERFACE)
    install(
        TARGETS glyph-scorer-core
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    )
endif()

message(STATUS "glyph-scorer ${PROJECT_VERSION}: C++${CMAKE_CXX_STANDARD} compiler ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
