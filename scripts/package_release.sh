#!/bin/sh
# Package one release-build scorer into the canonical release artifact names.
#
# Usage: scripts/package_release.sh <platform> [build-dir] [out-dir]
#   platform: linux-x64 | windows-x64
#
# Produces (in out-dir):
#   linux-x64:   libglyph_scorer-linux-x64.so
#                glyph-scorer-linux-x64
#   windows-x64: libglyph_scorer-windows-x64.dll
#
# The release supports two x86-64 targets. The Windows artifact is the DLL the
# miner loads; this release does not ship a Windows CLI.
#
# The source build tree is CMake's `release` or `windows-x64` preset output. The
# library has all runtime CPU paths in one file; this script never builds
# per-ISA artifacts.
#
# The C ABI version is read from include/glyph/scorer/glyph_scorer.h. It is the
# SONAME major of the Linux library (libglyph_scorer.so.<ABI>), so the header,
# CMake's SOVERSION, and the shipped asset stay in lockstep. The exported
# function list is also read from the header, so a new C ABI entry point cannot
# silently go missing from a release.
set -eu

PLATFORM="${1:?platform is required: linux-x64 or windows-x64}"
BUILD_DIR="${2:-build/release}"
OUT_DIR="${3:-dist}"

case "$PLATFORM" in
  linux-x64)
    EXT="so"
    LIB_SOURCE="$BUILD_DIR/libglyph_scorer.so"
    CLI_SOURCE="$BUILD_DIR/glyph-scorer"
    ;;
  windows-x64)
    EXT="dll"
    LIB_SOURCE="$BUILD_DIR/libglyph_scorer.dll"
    CLI_SOURCE=""
    ;;
  *)
    echo "unsupported platform: $PLATFORM (supported: linux-x64, windows-x64)" >&2
    exit 2
    ;;
esac

SCRIPT_DIR="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
HEADER="$SCRIPT_DIR/../include/glyph/scorer/glyph_scorer.h"
ABI="$(sed -n 's/^#define[[:space:]]\{1,\}GLYPH_SCORER_ABI_VERSION[[:space:]]\{1,\}\([0-9][0-9]*\)u.*/\1/p' "$HEADER" | head -1)"
if [ -z "$ABI" ]; then
  echo "cannot read GLYPH_SCORER_ABI_VERSION from $HEADER" >&2
  exit 1
fi

if [ ! -f "$LIB_SOURCE" ]; then
  echo "missing release library: $LIB_SOURCE" >&2
  exit 1
fi
if [ -n "$CLI_SOURCE" ] && [ ! -x "$CLI_SOURCE" ]; then
  echo "missing release CLI: $CLI_SOURCE" >&2
  exit 1
fi

LIB_ASSET="libglyph_scorer-$PLATFORM.$EXT"
LIB_PATH="$OUT_DIR/$LIB_ASSET"

mkdir -p "$OUT_DIR"
# -L follows the CMake version symlink and copies the real ELF file, so the
# asset hash never depends on the symlink layout of the build tree.
cp -L "$LIB_SOURCE" "$LIB_PATH"
chmod 0755 "$LIB_PATH"
if [ -n "$CLI_SOURCE" ]; then
  CLI_ASSET="glyph-scorer-$PLATFORM"
  CLI_PATH="$OUT_DIR/$CLI_ASSET"
  cp "$CLI_SOURCE" "$CLI_PATH"
  chmod 0755 "$CLI_PATH"
fi

# Reject a mislabeled platform artifact before it reaches a release.
if ! command -v file >/dev/null 2>&1; then
  echo "file(1) is required to verify artifact architecture" >&2
  exit 1
fi
check_architecture() {
  artifact="$1"
  description="$(file -b "$artifact")"
  case "$PLATFORM" in
    linux-x64)
      if ! printf '%s' "$description" | grep -Eq 'ELF 64-bit.*x86-64'; then
        echo "artifact $artifact is not a Linux x86-64 ELF: $description" >&2
        exit 1
      fi
      ;;
    windows-x64)
      if ! printf '%s' "$description" | grep -Eq 'PE32\+.*x86-64'; then
        echo "artifact $artifact is not a Windows x86-64 PE: $description" >&2
        exit 1
      fi
      ;;
  esac
}
check_architecture "$LIB_PATH"
if [ -n "${CLI_PATH:-}" ]; then
  check_architecture "$CLI_PATH"
fi

case "$PLATFORM" in
  linux-x64)
    if ! command -v readelf >/dev/null 2>&1; then
      echo "readelf(1) is required to verify the library SONAME" >&2
      exit 1
    fi
    SONAME="libglyph_scorer.so.$ABI"
    ACTUAL_SONAME="$(readelf -d "$LIB_PATH" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')"
    if [ "$ACTUAL_SONAME" != "$SONAME" ]; then
      echo "unexpected SONAME in $LIB_ASSET: '${ACTUAL_SONAME:-none}' (expected $SONAME)" >&2
      exit 1
    fi
    ;;
  windows-x64)
    # The DLL is loaded into the miner's process. A MinGW GNU runtime DLL would
    # be a missing dependency on a stock Windows host, so reject any dynamic
    # dependency beyond the system libraries.
    if [ -z "${OBJDUMP:-}" ]; then
      for candidate in x86_64-w64-mingw32-objdump objdump; do
        if command -v "$candidate" >/dev/null 2>&1; then
          OBJDUMP="$candidate"
          break
        fi
      done
    fi
    if [ -z "${OBJDUMP:-}" ]; then
      echo "objdump(1) is required to verify DLL imports" >&2
      exit 1
    fi
    DEPENDENCIES="$("$OBJDUMP" -p "$LIB_PATH" | sed -n 's/^[[:space:]]*DLL Name:[[:space:]]*//p')"
    for runtime in libstdc++-6.dll libgcc_s_seh-1.dll libgcc_s_dw2-1.dll libwinpthread-1.dll; do
      if printf '%s\n' "$DEPENDENCIES" | grep -Fxiq "$runtime"; then
        echo "$LIB_ASSET depends on the MinGW runtime DLL $runtime; link it with -static-libgcc -static-libstdc++" >&2
        exit 1
      fi
    done
    ;;
esac

# Every shipped library must export the full FFI surface the miner loads. The
# list comes from the public header instead of a hand-maintained copy.
EXPORTS="$(sed -n 's/^GLYPH_SCORER_API[^(]*[ *]\(glyph_[a-z0-9_]*\)(.*/\1/p' "$HEADER")"
if [ -z "$EXPORTS" ]; then
  echo "cannot read the exported C ABI from $HEADER" >&2
  exit 1
fi
if [ "$PLATFORM" = "windows-x64" ]; then
  if [ -z "${NM:-}" ]; then
    for candidate in x86_64-w64-mingw32-nm nm; do
      if command -v "$candidate" >/dev/null 2>&1; then
        NM="$candidate"
        break
      fi
    done
  fi
  if [ -z "${NM:-}" ]; then
    echo "nm(1) is required to verify the exported FFI symbols" >&2
    exit 1
  fi
  SYMBOLS="$("$NM" -g "$LIB_PATH" 2>/dev/null || true)"
else
  if ! command -v nm >/dev/null 2>&1; then
    echo "nm(1) is required to verify the exported FFI symbols" >&2
    exit 1
  fi
  SYMBOLS="$(nm -D -g "$LIB_PATH" 2>/dev/null || nm -g "$LIB_PATH" 2>/dev/null || true)"
fi
for symbol in $EXPORTS; do
  if ! printf '%s\n' "$SYMBOLS" | grep -qE "[[:space:]]${symbol}\$"; then
    echo "release library does not export $symbol" >&2
    exit 1
  fi
done

printf 'packaged %s (%s exported C ABI symbols)\n' "$LIB_ASSET" "$(printf '%s\n' "$EXPORTS" | wc -l)"
if [ -n "${CLI_ASSET:-}" ]; then
  printf 'packaged %s\n' "$CLI_ASSET"
fi
