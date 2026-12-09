#!/bin/bash
# Build + smoke test (Meson only).
#
#   ./test-build.sh              # configure if needed, build, run the unit tests, smoke test
#   ./test-build.sh --clean      # wipe the build directory first
#
# Meson is the only build system: there is no Makefile, and every artifact lands
# in ./build so `meson test` and the test shell scripts find a stable path.
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"

BUILD="$ROOT/build"
[ "${1:-}" = "--clean" ] && rm -rf "$BUILD"

if [ -f "$BUILD/build.ninja" ]; then
    meson setup --reconfigure "$BUILD" "$ROOT" >/dev/null
else
    meson setup "$BUILD" "$ROOT" >/dev/null
fi

meson compile -C "$BUILD"

echo
echo "binaries (build/):"
ls -l "$BUILD"/dinit "$BUILD"/dinitctl "$BUILD"/dinit-check \
      "$BUILD"/dinit-monitor "$BUILD"/shutdown \
    | awk '{print "  " $9 "\t" $5 " bytes"}'

echo
echo "unit tests ..."
meson test -C "$BUILD" --print-errorlogs load-tests state-tests envtests \
    iostreamtests proctests cptests

echo
echo "smoke test (user mode) ..."
TMPD="$(mktemp -d)"
cleanup() {
    for p in $(pgrep -f "$TMPD/svc" 2>/dev/null); do kill -9 "$p" 2>/dev/null || true; done
    rm -rf "$TMPD"
}
trap cleanup EXIT

mkdir -p "$TMPD/svc"
printf 'type = internal\n' > "$TMPD/svc/boot"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$TMPD/svc/app"

setsid "$BUILD/dinit" -d "$TMPD/svc" -p "$TMPD/s.sock" -u --quiet >"$TMPD/dinit.log" 2>&1 &
dpid=$!
for _ in $(seq 1 40); do [ -S "$TMPD/s.sock" ] && break; sleep 0.05; done

"$BUILD/dinitctl" -p "$TMPD/s.sock" start app
"$BUILD/dinitctl" -p "$TMPD/s.sock" status app
"$BUILD/dinitctl" -p "$TMPD/s.sock" stop app
timeout 5 "$BUILD/dinitctl" -p "$TMPD/s.sock" shutdown
wait "$dpid" 2>/dev/null || true

echo "smoke test OK"