include_guard(GLOBAL)

# Apply the project warning set to a target.
#
# Usage:
#   glyph_scorer_set_warnings(<target> [PRIVATE|INTERFACE|PUBLIC])
#
# The optional second argument is the CMake scope; it defaults to PRIVATE so interface
# option targets can opt into INTERFACE propagation explicitly.
function(glyph_scorer_set_warnings target)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "glyph_scorer_set_warnings: unknown target '${target}'")
    endif()

    set(scope PRIVATE)
    if(ARGC GREATER 1)
        set(scope ${ARGV1})
    endif()

    if(MSVC)
        target_compile_options(
            ${target} ${scope}
            /W4
            /permissive-
            /Zc:__cplusplus
            /utf-8
            /EHsc
        )
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(
            ${target} ${scope}
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wsign-conversion
            -Wshadow
            -Wcast-align
            -Wcast-qual
            -Wdouble-promotion
            -Wformat=2
            -Wimplicit-fallthrough
            -Wnon-virtual-dtor
            -Wnull-dereference
            -Wold-style-cast
            -Woverloaded-virtual
            -Wundef
            -Wunused
            -Wvla
        )
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target} ${scope} -Wdocumentation -Wno-unused-parameter)
        endif()
    else()
        message(WARNING "glyph_scorer_set_warnings: no warning set for '${CMAKE_CXX_COMPILER_ID}'")
    endif()
endfunction()

# Promote the warning set to errors. Kept separate because local development presets may
# prefer warnings while CI presets treat them as failures.
function(glyph_scorer_set_warnings_as_errors target)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "glyph_scorer_set_warnings_as_errors: unknown target '${target}'")
    endif()

    set(scope PRIVATE)
    if(ARGC GREATER 1)
        set(scope ${ARGV1})
    endif()

    if(MSVC)
        target_compile_options(${target} ${scope} /WX)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} ${scope} -Werror)
    endif()
endfunction()
