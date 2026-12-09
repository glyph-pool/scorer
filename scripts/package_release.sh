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
set -eu

PLATFORM="${1:?platform is required: linux-x64, linux-arm64, darwin-x64, darwin-arm64}"
BUILD_DIR="${2:-build/release}"
OUT_DIR="${3:-dist}"

case "$PLATFORM" in
  linux-*) EXT="so"; LIB_SOURCE="$BUILD_DIR/libglyph_scorer.so" ;;
  darwin-*) EXT="dylib"; LIB_SOURCE="$BUILD_DIR/libglyph_scorer.dylib" ;;
  *) echo "unsupported platform: $PLATFORM" >&2; exit 2 ;;
esac

if [ ! -e "$LIB_SOURCE" ]; then
  echo "missing release library: $LIB_SOURCE" >&2
  exit 1
fi
if [ ! -x "$BUILD_DIR/glyph-scorer" ]; then
  echo "missing release CLI: $BUILD_DIR/glyph-scorer" >&2
  exit 1
fi

LIB_ASSET="libglyph_scorer-$PLATFORM.$EXT"
CLI_ASSET="glyph-scorer-$PLATFORM"

mkdir -p "$OUT_DIR"
# -L follows the CMake version symlink and copies the real ELF/Mach-O file.
cp -L "$LIB_SOURCE" "$OUT_DIR/$LIB_ASSET"
cp "$BUILD_DIR/glyph-scorer" "$OUT_DIR/$CLI_ASSET"
chmod 0755 "$OUT_DIR/$LIB_ASSET" "$OUT_DIR/$CLI_ASSET"

case "$PLATFORM" in
  darwin-*)
    # Keep the bundle-relative install name; Bun dlopen()s by absolute path.
    install_name_tool -id "@rpath/libglyph_scorer.dylib" "$OUT_DIR/$LIB_ASSET"
    ID="$(otool -D "$OUT_DIR/$LIB_ASSET" | sed -n '2p')"
    case "$ID" in
      @rpath/libglyph_scorer.dylib) ;;
      *) echo "unexpected dylib install name: $ID" >&2; exit 1 ;;
    esac
    ;;
esac

# Every shipped library must contain the ABI marker symbols. This is not a
# substitute for running the FFI smoke test; it catches an empty or stale build.
if command -v nm >/dev/null 2>&1; then
  if ! nm -g "$OUT_DIR/$LIB_ASSET" 2>/dev/null | grep -q "glyph_scorer_abi_version"; then
    echo "release library does not export glyph_scorer_abi_version" >&2
    exit 1
  fi
fi

printf 'packaged %s\n' "$LIB_ASSET"
printf 'packaged %s\n' "$CLI_ASSET"
