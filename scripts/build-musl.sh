#!/bin/sh
# Build dinit-c23 against musl libc (static), via Meson.
#
# This is the "one variant only" convenience wrapper; scripts/build-meson.sh
# builds glibc + musl + capabilities together.
#
# Usage:  sh scripts/build-musl.sh [extra meson args...]
#   MUSL_BIN=/path/to/musl/bin    directory holding musl-gcc
#   BUILD_DIR=...                 build directory (default: meson-musl)
set -e

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

MUSL_BIN=${MUSL_BIN:-/home/user/musl/bin}
BUILD_DIR=${BUILD_DIR:-$ROOT/meson-musl}

if [ -n "$MUSL_CC" ]; then
    cc="$MUSL_CC"
elif [ -x "$MUSL_BIN/musl-gcc" ]; then
    cc="$MUSL_BIN/musl-gcc"
elif command -v musl-gcc >/dev/null 2>&1; then
    cc=musl-gcc
else
    echo "error: no musl compiler found; set MUSL_CC=/path/to/musl-gcc" >&2
    exit 1
fi

# musl-gcc's specs drop /usr/include entirely. Feed it the kernel UAPI headers if
# it cannot see them already (harmless when they are already in the musl sysroot).
if ! printf '#include <linux/limits.h>\n' | "$cc" -E -x c - >/dev/null 2>&1; then
    sysinc=$("$cc" -print-file-name=include 2>/dev/null)
    root=$(dirname "$(dirname "$sysinc")")
    if [ -d "$root/include" ] && [ ! -e "$root/include/linux" ] && [ -d /usr/include/linux ]; then
        echo "linking kernel UAPI headers into $root/include"
        ln -sfn /usr/include/linux "$root/include/linux"
        ln -sfn /usr/include/asm-generic "$root/include/asm-generic" 2>/dev/null || true
        for d in /usr/include/*-linux-gnu/asm; do
            [ -d "$d" ] && ln -sfn "$d" "$root/include/asm" && break
        done
    fi
fi

# The cross file names the compiler as "musl-gcc", so it has to be on PATH for
# Meson's compiler check as well as for the compile steps.
case "$cc" in
    */*) PATH="$(dirname "$cc"):$PATH"; export PATH ;;
esac

echo "building with $cc (static) into $BUILD_DIR"

if [ -f "$BUILD_DIR/build.ninja" ]; then
    meson setup --reconfigure "$BUILD_DIR" "$ROOT" --cross-file "$ROOT/meson-musl.ini" "$@" >/dev/null
else
    meson setup "$BUILD_DIR" "$ROOT" --cross-file "$ROOT/meson-musl.ini" "$@" >/dev/null
fi

exec meson compile -C "$BUILD_DIR"