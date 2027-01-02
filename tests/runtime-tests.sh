#!/bin/bash
# Runtime behaviour that only exists once dinit is running: systemd activation sockets,
# ready-notification, stop-timeout, the restart policy, and the run-in-cgroup refusal path.
#
# The engine is tests/runtime-tests.py, which starts dinit as an ordinary user process
# ("-u", no PID1 duties) and drives it with dinitctl. This wrapper adds the side-by-side half: when
# DINIT_REF points at a reference build, the same tests run against it and the two transcripts are
# compared, so a message or a state that differs shows up as a failure rather than as a note.
#
# SPDX-License-Identifier: 0BSD
# Copyright (c) 2026 hanyu14421.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
NEW=${DINIT_NEW:-$HERE/../build}
REF=${DINIT_REF:-}
PY=python3
ROOT=$(mktemp -d "${TMPDIR:-/tmp}/runtime-tests-XXXXXX")
trap 'rm -rf "$ROOT"' EXIT

PASS=0
FAIL=0
ok() { printf 'PASS  %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf 'FAIL  %s (%s)\n' "$1" "$2"; FAIL=$((FAIL + 1)); }

if ! command -v "$PY" > /dev/null 2>&1; then
    echo "SKIP: no python3"
    exit 77
fi

# pids and wall-clock durations differ between runs by nature; everything else must match.
normalise() {
    sed -E 's/(LISTEN_PID|pid)=[0-9]+/\1=<pid>/; s/took [0-9.]+s/took <t>/' "$1"
}

if ! "$PY" "$HERE/runtime-tests.py" --bindir "$NEW" > "$ROOT/new.txt" 2>&1; then
    cat "$ROOT/new.txt"
    bad "runtime-tests (port)" "a test failed"
else
    ok "runtime-tests (port)"
fi

if [ -n "$REF" ]; then
    if ! "$PY" "$HERE/runtime-tests.py" --bindir "$REF" > "$ROOT/ref.txt" 2>&1; then
        cat "$ROOT/ref.txt"
        bad "runtime-tests (reference)" "the reference build failed its own tests"
    else
        ok "runtime-tests (reference)"
        normalise "$ROOT/new.txt" > "$ROOT/new.n"
        normalise "$ROOT/ref.txt" > "$ROOT/ref.n"
        if diff -u "$ROOT/ref.n" "$ROOT/new.n" > "$ROOT/diff.txt"; then
            ok "runtime-tests (transcripts identical)"
        else
            cat "$ROOT/diff.txt"
            bad "runtime-tests (transcripts identical)" "see the diff above"
        fi
    fi
fi

printf '\n%d passed, %d failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
