#!/usr/bin/env bash
# Verifies the AVX2 and AVX-512 core template instantiations were not merged by
# the linker. Run on a Linux x86_64 release library.
set -euo pipefail

lib="${1:-build/release/libglyph_scorer.so}"
if [[ ! -f "$lib" ]]; then
    echo "missing library: $lib" >&2
    exit 2
fi

symbols="$(nm -C "$lib")"
if ! grep -q 'score_engine_avx2::ScoreBpp9000' <<<"$symbols"; then
    echo "missing AVX2 core instantiation" >&2
    exit 1
fi
if ! grep -q 'score_engine_avx512::ScoreBpp9000' <<<"$symbols"; then
    echo "missing AVX-512 core instantiation" >&2
    exit 1
fi
if grep -q 'score_engine::ScoreBpp9000' <<<"$symbols"; then
    echo "found merged score_engine::ScoreBpp9000 symbol" >&2
    exit 1
fi
echo "ODR OK: avx2 and avx512 instantiate distinct ScoreBpp9000 symbols"
