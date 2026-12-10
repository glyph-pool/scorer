#!/bin/sh
# Package one release-build scorer into the canonical release artifact names.
#
# Usage: scripts/package_release.sh <platform> [build-dir] [out-dir]
#   platform: linux-x64 | linux-arm64 | darwin-x64 | darwin-arm64
#
# Produces (in out-dir):
#   libglyph_scorer-<platform>.so | libglyph_scorer-<platform>.dylib
#   glyph-scorer-<platform>
#
# The source build tree is CMake's release preset output. The library has all
# runtime CPU paths in one file; this script never builds per-ISA artifacts.
#
# The C ABI version is read from include/glyph/scorer/glyph_scorer.h. It is the
# SONAME major of the Linux library (libglyph_scorer.so.<ABI>), so the header,
# CMake's SOVERSION, and the shipped asset stay in lockstep.
set -eu

PLATFORM="${1:?platform is required: linux-x64, linux-arm64, darwin-x64, darwin-arm64}"
BUILD_DIR="${2:-build/release}"
OUT_DIR="${3:-dist}"

case "$PLATFORM" in
  linux-x64 | linux-arm64 | darwin-x64 | darwin-arm64) ;;
  *)
    echo "unsupported platform: $PLATFORM" >&2
    exit 2
    ;;
esac

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
HEADER="$SCRIPT_DIR/../include/glyph/scorer/glyph_scorer.h"
ABI="$(sed -n 's/^#define[[:space:]]\{1,\}GLYPH_SCORER_ABI_VERSION[[:space:]]\{1,\}\([0-9][0-9]*\)u.*/\1/p' "$HEADER" | head -1)"
if [ -z "$ABI" ]; then
  echo "cannot read GLYPH_SCORER_ABI_VERSION from $HEADER" >&2
  exit 1
fi

case "$PLATFORM" in
  linux-*)
    EXT="so"
    LIB_SOURCE="$BUILD_DIR/libglyph_scorer.so"
    SONAME="libglyph_scorer.so.$ABI"
    ;;
  darwin-*)
    EXT="dylib"
    LIB_SOURCE="$BUILD_DIR/libglyph_scorer.dylib"
    ;;
esac

if [ ! -f "$LIB_SOURCE" ]; then
  echo "missing release library: $LIB_SOURCE" >&2
  exit 1
fi
if [ ! -x "$BUILD_DIR/glyph-scorer" ]; then
  echo "missing release CLI: $BUILD_DIR/glyph-scorer" >&2
  exit 1
fi

LIB_ASSET="libglyph_scorer-$PLATFORM.$EXT"
CLI_ASSET="glyph-scorer-$PLATFORM"
LIB_PATH="$OUT_DIR/$LIB_ASSET"
CLI_PATH="$OUT_DIR/$CLI_ASSET"

mkdir -p "$OUT_DIR"
# -L follows the CMake version symlink and copies the real ELF/Mach-O file, so
# the asset hash never depends on the symlink layout of the build tree.
cp -L "$LIB_SOURCE" "$LIB_PATH"
cp "$BUILD_DIR/glyph-scorer" "$CLI_PATH"
chmod 0755 "$LIB_PATH" "$CLI_PATH"

# Reject a mislabeled platform artifact before it reaches a release.
if ! command -v file >/dev/null 2>&1; then
  echo "file(1) is required to verify artifact architecture" >&2
  exit 1
fi
case "$PLATFORM" in
  *-x64) ARCH_PATTERN='x86-64|x86_64' ;;
  *-arm64) ARCH_PATTERN='aarch64|arm64' ;;
esac
for artifact in "$LIB_PATH" "$CLI_PATH"; do
  description="$(file -b "$artifact")"
  if ! printf '%s' "$description" | grep -Eq "$ARCH_PATTERN"; then
    echo "artifact $artifact is not $PLATFORM: $description" >&2
    exit 1
  fi
done

case "$PLATFORM" in
  linux-*)
    if ! command -v readelf >/dev/null 2>&1; then
      echo "readelf(1) is required to verify the library SONAME" >&2
      exit 1
    fi
    ACTUAL_SONAME="$(readelf -d "$LIB_PATH" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')"
    if [ "$ACTUAL_SONAME" != "$SONAME" ]; then
      echo "unexpected SONAME in $LIB_ASSET: '${ACTUAL_SONAME:-none}' (expected $SONAME)" >&2
      exit 1
    fi
    ;;
  darwin-*)
    # Keep the bundle-relative install name; Bun dlopen()s by absolute path.
    install_name_tool -id "@rpath/libglyph_scorer.dylib" "$LIB_PATH"
    INSTALL_NAME="$(otool -D "$LIB_PATH" | sed -n '2s/^[[:space:]]*//p')"
    case "$INSTALL_NAME" in
      @rpath/libglyph_scorer.dylib) ;;
      *)
        echo "unexpected dylib install name: '${INSTALL_NAME:-none}'" >&2
        exit 1
        ;;
    esac
    ;;
esac

# Every shipped library must export the full FFI surface the miner loads. This
# is not a substitute for running the FFI smoke test; it catches an empty,
# stale, or visibility-broken build.
if ! command -v nm >/dev/null 2>&1; then
  echo "nm(1) is required to verify the exported FFI symbols" >&2
  exit 1
fi
SYMBOLS="$(nm -g "$LIB_PATH" 2>/dev/null || true)"
for symbol in \
  glyph_scorer_version \
  glyph_scorer_abi_version \
  glyph_scorer_cpu_backend \
  glyph_scorer_capabilities \
  glyph_scorer_init \
  glyph_scorer_shutdown \
  glyph_score_with_parent; do
  if ! printf '%s\n' "$SYMBOLS" | grep -q "$symbol"; then
    echo "release library does not export $symbol" >&2
    exit 1
  fi
done

printf 'packaged %s\n' "$LIB_ASSET"
printf 'packaged %s\n' "$CLI_ASSET"
