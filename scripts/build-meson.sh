#!/bin/bash
# Build and test all three Meson variants: glibc, musl (static), glibc+capabilities.
#
#   ./scripts/build-meson.sh            # build + run the test suite
#   ./scripts/build-meson.sh --build    # build only
#
# Environment:
#   MUSL_BIN   directory holding musl-gcc          (default /home/user/musl/bin)
#   CAP_ROOT   sysroot with the libcap package     (default /tmp/caproot2)
#   DINIT_REF  reference build for console-tests; skipped when unset/missing
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
MUSL_BIN=${MUSL_BIN:-/home/user/musl/bin}
CAP_ROOT=${CAP_ROOT:-/tmp/caproot2}
REF=${DINIT_REF:-/home/user/.doubao/agent_mode/workspace/ref/dinit-master/src}
REFSET=""
DO_TEST=1
[ -d "$REF" ] && REFSET="-Dreference_bindir=$REF"
[ "${1:-}" = "--build" ] && DO_TEST=0

fail=0

setup() { # setup <builddir> [extra meson args...]
    local dir=$1; shift
    if [ -f "$dir/build.ninja" ]; then
        meson setup --reconfigure "$dir" "$ROOT" "$@" > /dev/null || return 1
    else
        meson setup "$dir" "$ROOT" "$@" > /dev/null || return 1
    fi
}

run_variant() { # run_variant <label> <builddir> [compile env prefix...]
    local label=$1 dir=$2; shift 2
    printf '=== %s\n' "$label"
    if ! env "$@" meson compile -C "$dir"; then
        echo "build failed: $label"; fail=1; return
    fi
    [ "$DO_TEST" = 1 ] || return
    if ! env "$@" meson test -C "$dir" --print-errorlogs; then
        echo "tests failed: $label"; fail=1
    fi
}

setup "$ROOT/meson-glibc" $REFSET || { echo "configure failed: glibc"; exit 1; }
PATH="$MUSL_BIN:$PATH" setup "$ROOT/meson-musl" --cross-file "$ROOT/meson-musl.ini" $REFSET \
    || { echo "configure failed: musl"; exit 1; }

run_variant "glibc" "$ROOT/meson-glibc" PATH="$PATH"
run_variant "musl (static)" "$ROOT/meson-musl" PATH="$MUSL_BIN:$PATH"

if [ -d "$CAP_ROOT/usr/include" ]; then
    setup "$ROOT/meson-cap" -Dcapabilities=enabled -Dcap_root="$CAP_ROOT" \
        || { echo "configure failed: capabilities"; exit 1; }
    run_variant "glibc + capabilities" "$ROOT/meson-cap" PATH="$PATH"
else
    echo "=== capabilities skipped (no sysroot at $CAP_ROOT)"
fi

exit $fail