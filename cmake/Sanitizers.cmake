include_guard(GLOBAL)

# Enable a sanitizer build for one target.
#
# Usage:
#   glyph_scorer_enable_sanitizers(<target> [PRIVATE|INTERFACE|PUBLIC])
#
# The sanitizer set comes from GLYPH_SCORER_SANITIZER, which is either
# "address,undefined" (ASan + UBSan) or "thread" (TSan). Address and thread
# sanitizers are mutually exclusive; the caller picks one through the preset.
function(glyph_scorer_enable_sanitizers target)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "glyph_scorer_enable_sanitizers: unknown target '${target}'")
    endif()

    set(scope PRIVATE)
    if(ARGC GREATER 1)
        set(scope ${ARGV1})
    endif()

    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(WARNING "glyph_scorer_enable_sanitizers: sanitizers require GCC or Clang")
        return()
    endif()

    set(sanitizers "${GLYPH_SCORER_SANITIZER}")
    if(sanitizers STREQUAL "")
        set(sanitizers "address,undefined")
    endif()

    if(sanitizers STREQUAL "thread")
        set(flags -fsanitize=thread -fno-omit-frame-pointer -g)
    elseif(sanitizers STREQUAL "address,undefined" OR sanitizers STREQUAL "address" OR sanitizers STREQUAL "undefined")
        string(REPLACE ";" "," sanitizers "${sanitizers}")
        set(flags -fsanitize=${sanitizers} -fno-omit-frame-pointer -fno-sanitize-recover=all -g)
    else()
        message(FATAL_ERROR "Unsupported GLYPH_SCORER_SANITIZER='${sanitizers}'")
    endif()

    target_compile_options(${target} ${scope} ${flags})
    target_link_options(${target} ${scope} ${flags})
endfunction()
