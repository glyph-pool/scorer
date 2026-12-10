#define GLYPH_CORE_NAMESPACE avx2
#define GLYPH_CORE_ENGINE_NAMESPACE score_engine_avx2
#define GLYPH_CORE_ROLLING 1

// Each ISA TU gets its own copy of the core templates. The AVX-512 class has
// extra members under __AVX512F__, so merging the two COMDATs in one DSO would
// be undefined behavior. Rename the upstream namespace before including it.
#define score_engine score_engine_avx2
#include "core_impl.inc"
#undef score_engine
