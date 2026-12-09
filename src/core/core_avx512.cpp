#define GLYPH_CORE_NAMESPACE avx512
#define GLYPH_CORE_ENGINE_NAMESPACE score_engine_avx512

// See core_avx2.cpp: keep the two template instantiations distinct.
#define score_engine score_engine_avx512
#include "core_impl.inc"
#undef score_engine
