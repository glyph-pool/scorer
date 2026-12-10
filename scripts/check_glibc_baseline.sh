#!/bin/sh
# Verify Linux release artifacts do not require newer glibc/libstdc++ symbols
# than the release baseline.
#
# Usage:
#   scripts/check_glibc_baseline.sh <artifact> [artifact ...]
#
# Override the baseline when re-measuring a deliberate toolchain change:
#   MAX_GLIBC=2.32 MAX_GLIBCXX=3.4.19 scripts/check_glibc_baseline.sh ...
#
# Run this for artifacts built on the release image. A local development build
# on a newer distribution can legitimately reference newer symbols.
set -eu

MAX_GLIBC="${MAX_GLIBC:-2.32}"
MAX_GLIBCXX="${MAX_GLIBCXX:-3.4.19}"
OBJDUMP_BIN="${OBJDUMP:-objdump}"

if [ "$#" -eq 0 ]; then
  echo "usage: $0 <artifact> [artifact ...]" >&2
  exit 2
fi
if ! command -v "$OBJDUMP_BIN" >/dev/null 2>&1; then
  echo "$OBJDUMP_BIN is required to inspect symbol versions" >&2
  exit 1
fi

# Fail if the highest needed version is newer than the allowed maximum.
check_version() {
  label="$1"
  actual="$2"
  maximum="$3"
  artifact="$4"
  if [ -z "$actual" ]; then
    echo "$artifact: no $label symbol versions found" >&2
    exit 1
  fi
  highest="$(printf '%s\n%s\n' "$maximum" "$actual" | sort -V | tail -1)"
  if [ "$highest" != "$maximum" ]; then
    echo "$artifact: requires $label $actual, newer than the release baseline $maximum" >&2
    exit 1
  fi
  printf '%s: %s max %s (baseline %s)\n' "$artifact" "$label" "$actual" "$maximum"
}

for artifact in "$@"; do
  if [ ! -f "$artifact" ]; then
    echo "missing artifact: $artifact" >&2
    exit 1
  fi
  symbols="$("$OBJDUMP_BIN" -T "$artifact" 2>/dev/null || true)"
  glibc="$(printf '%s\n' "$symbols" | grep -oE 'GLIBC_[0-9]+(\.[0-9]+)+' | sed 's/^GLIBC_//' | sort -uV | tail -1 || true)"
  glibcxx="$(printf '%s\n' "$symbols" | grep -oE 'GLIBCXX_[0-9]+(\.[0-9]+)+' | sed 's/^GLIBCXX_//' | sort -uV | tail -1 || true)"
  check_version glibc "$glibc" "$MAX_GLIBC" "$artifact"
  check_version libstdc++ "$glibcxx" "$MAX_GLIBCXX" "$artifact"
done
