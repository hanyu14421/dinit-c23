#!/bin/bash
# A child that exits immediately must still be seen to exit.
#
# The daemon forks and then registers a child watcher as two separate steps, where the ideal
# would be to hand both to the loop in one operation. That leaves a window: the child may exit
# before the watcher exists. The window is not a hole, for a reason worth stating rather than
# assuming: nothing in this port reaps with waitpid(-1). The event loop reaps only pids it has a
# watcher for (waitid(P_PID, ...) over loop->children), and the start path runs to completion --
# fork, register the watcher -- inside one event-loop callback, so the loop cannot consume the
# child's SIGCHLD record in between. The status is therefore still waitable when the watcher is
# added.
#
# This script is the runtime check of that argument: a service whose command exits as fast as
# the kernel allows, started in a loop, must always report its exit status and never hang.
#
#   usage: bash tests/instant-exit-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default meson-glibc)

set -u

HERE=$(dirname "$0")
ROOT="$(cd "$HERE" && pwd)/instant-exit-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS instant-exit/$1"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL instant-exit/$1: $2"
    [ -n "$VERBOSE" ] && [ -n "${3:-}" ] && sed -e 's/^/    /' "$3"
}

[ -x "$NEW/dinit" ] || { echo "SKIP instant-exit: no dinit in $NEW"; exit 77; }

rm -rf "$ROOT"
mkdir -p "$ROOT"

make_svc() {
    local d=$1 command=$2
    rm -rf "$d"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = %s\n' "$command" > "$d/svc/app"
}

# One run: dinit -u starts the service, waits for it, and shuts down. `timeout` turns the
# failure mode we care about -- a lost exit status, i.e. the service never leaves STARTED --
# into a visible timeout instead of a hung test.
run_once() {
    local d=$1 out=$2
    timeout 10 "$NEW/dinit" -d "$d/svc" -p "$d/sock" -u app > "$out" 2>&1 < /dev/null
    return $?
}

# ---------------------------------------------------------------------------
# 1. immediate exit with a non-zero code: every iteration must report it
# ---------------------------------------------------------------------------
case_exit_7() {
    local iterations=40 i d out rc
    d="$ROOT/exit7"
    make_svc "$d" '/bin/sh -c "exit 7"'
    for i in $(seq 1 $iterations); do
        out="$ROOT/exit7.$i.log"
        rm -rf "$d/sock"
        run_once "$d" "$out"; rc=$?
        if [ $rc -eq 124 ]; then
            bad exit-7 "iteration $i: the service never finished (timeout)" "$out"; return
        fi
        if ! grep -q "terminated with exit code 7" "$out"; then
            bad exit-7 "iteration $i: no exit status 7 reported (rc=$rc)" "$out"; return
        fi
        if ! grep -q "STOPPD" "$out"; then
            bad exit-7 "iteration $i: the service was never stopped" "$out"; return
        fi
    done
    ok exit-7
}

# ---------------------------------------------------------------------------
# 2. immediate clean exit: same window, the clean case
# ---------------------------------------------------------------------------
case_exit_0() {
    local iterations=20 i d out rc
    d="$ROOT/exit0"
    make_svc "$d" '/bin/true'
    for i in $(seq 1 $iterations); do
        out="$ROOT/exit0.$i.log"
        rm -rf "$d/sock"
        run_once "$d" "$out"; rc=$?
        if [ $rc -eq 124 ]; then
            bad exit-0 "iteration $i: the service never finished (timeout)" "$out"; return
        fi
        if ! grep -q "STOPPD" "$out"; then
            bad exit-0 "iteration $i: the service was never stopped" "$out"; return
        fi
        case $(cat "$out") in
            *"exited with an error"*|*"terminated with exit code"*)
                bad exit-0 "iteration $i: a clean exit was reported as a failure" "$out"; return ;;
        esac
    done
    ok exit-0
}

# ---------------------------------------------------------------------------
# 3. instant death by signal: the other half of the status encoding
# ---------------------------------------------------------------------------
case_killed() {
    local iterations=10 i d out rc
    d="$ROOT/killed"
    make_svc "$d" '/bin/sh -c "kill -TERM $$"'
    for i in $(seq 1 $iterations); do
        out="$ROOT/killed.$i.log"
        rm -rf "$d/sock"
        run_once "$d" "$out"; rc=$?
        if [ $rc -eq 124 ]; then
            bad killed "iteration $i: the service never finished (timeout)" "$out"; return
        fi
        if ! grep -q "STOPPD" "$out"; then
            bad killed "iteration $i: the service was never stopped" "$out"; return
        fi
    done
    ok killed
}

case_exit_7
case_exit_0
case_killed

echo
echo "$pass passed, $fail failed"
[ -n "$failed_cases" ] && echo "failed:$failed_cases"
[ "$fail" -eq 0 ]
