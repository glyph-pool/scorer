#pragma once

// GLYPH_SCORER_VERSION_STRING is supplied by CMake as
//   <semver>+g<12-hex-git-sha>
// The fallback keeps standalone header users compiling without the build system.
#ifndef GLYPH_SCORER_VERSION_STRING
#define GLYPH_SCORER_VERSION_STRING "0.1.0+g000000000000"
#endif

