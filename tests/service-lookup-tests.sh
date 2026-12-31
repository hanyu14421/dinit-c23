#!/bin/bash
# Service description lookup, and how a failed dependency load is classified.
#
# Two defects found by running upstream's own integration suite (src/igr-tests, 30 cases)
# against this port; both are reproduced here so they no longer need the upstream tree.
#
# 1. "<name>.d" shadowed "<name>".
#    find_service_file() probed "<dir>/<name>.d" *before* "<dir>/<name>". A service
#    directory that contains the conventional "<service>.d" directory (that is where
#    'waits-for.d' / 'before.d' / 'after.d' links live) therefore resolved the service to
#    that directory, and the parse failed with EISDIR: "cannot read service description:
#    Is a directory". A tree with "boot.d" could not start 'boot' at all. Upstream opens the
#    name and nothing else.
#
# 2. A dependency failure was reported as an out-of-memory error in the description.
#    update_depenencies() returns false both for allocation failure and for "a dependency
#    could not be loaded"; the caller treated every false as OOM. Consequences: the log said
#    "out of memory adding dependencies" for a missing dependency or an ordering cycle, and
#    the daemon answered SERVICE_DESC_ERR where upstream answers SERVICE_LOAD_ERR, so dinitctl
#    printed "error in service description." instead of "error loading service (or dependency
#    of service)". Upstream rethrows every dependency failure as service_load_exc.
#
#   usage: bash tests/service-lookup-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default ../meson-glibc)

set -u

HERE=$(dirname "$0")
ROOT="$(cd "$HERE" && pwd)/lookup-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS lookup/$1"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL lookup/$1: $2"
    [ -n "$VERBOSE" ] && [ -n "${3:-}" ] && sed -e 's/^/    /' "$3"
}

[ -x "$NEW/dinit" ] || { echo "SKIP lookup: no dinit in $NEW"; exit 77; }
[ -x "$NEW/dinitctl" ] || { echo "SKIP lookup: no dinitctl in $NEW"; exit 77; }

rm -rf "$ROOT"
mkdir -p "$ROOT"

DINIT_PID=""

# Start a daemon against $1 as the service directory; wait until its control socket answers.
start_daemon() {
    local sd=$1 sock=$2 log=$3 quiet=-q
    # "console" keeps dinit's own output in the log (no -q), which the OOM assertion needs.
    [ "${4:-}" = "console" ] && quiet=""
    "$NEW/dinit" -u -d "$sd" -p "$sock" $quiet > "$log" 2>&1 &
    DINIT_PID=$!
    local i
    for i in $(seq 1 100); do
        [ -S "$sock" ] && return 0
        kill -0 "$DINIT_PID" 2>/dev/null || break
        sleep 0.05
    done
    return 1
}

stop_daemon() {
    local sock=$1
    if [ -n "$DINIT_PID" ] && kill -0 "$DINIT_PID" 2>/dev/null; then
        "$NEW/dinitctl" -p "$sock" shutdown > /dev/null 2>&1
        wait "$DINIT_PID" 2>/dev/null
    fi
    DINIT_PID=""
}

# ---------------------------------------------------------------------------
# 1. "<service>.d" must not shadow "<service>"
# ---------------------------------------------------------------------------

# boot_loads <case> <service dir> : the daemon must come up and start 'boot' from the file
# 'boot', even when a directory of the same name plus ".d" sits next to it.
boot_loads() {
    local case_name=$1 sd=$2
    local d="$ROOT/$case_name"
    local log="$d/out"
    mkdir -p "$d"

    if ! start_daemon "$sd" "$d/sock" "$log" console; then
        bad "$case_name" "daemon did not come up" "$log"
        stop_daemon "$d/sock"
        return
    fi
    local i
    for i in $(seq 1 100); do
        grep -q "OK.*boot" "$log" && break
        sleep 0.05
    done
    local started=0
    grep -q "OK.*boot" "$log" && started=1
    stop_daemon "$d/sock"

    if [ $started -ne 1 ]; then
        bad "$case_name" "boot was not started" "$log"
        return
    fi
    if grep -qi "Is a directory" "$log"; then
        bad "$case_name" "boot.d was opened as the service description" "$log"
        return
    fi
    ok "$case_name"
}

# 1a. boot plus an empty boot.d, no setting refers to it.
case_dotd_bare() {
    local d="$ROOT/dotd-bare"
    mkdir -p "$d/svc/boot.d"
    printf 'type = internal\n' > "$d/svc/boot"
    boot_loads dotd-bare "$d/svc"
}

# 1b. boot whose 'waits-for.d' really is boot.d: the setting must be honoured, and the
#     service must still be read from the file 'boot'.
case_dotd_waits_for() {
    local d="$ROOT/dotd-waits-for"
    mkdir -p "$d/svc/boot.d"
    printf 'type = internal\nwaits-for.d = boot.d\n' > "$d/svc/boot"
    printf 'type = internal\n' > "$d/svc/extra"
    ln -s ../extra "$d/svc/boot.d/extra"
    boot_loads dotd-waits-for "$d/svc"
}

# 1c. A "<service>.d" directory is a dependency directory only when the description names
#     it. Upstream derives every one of them from a setting ('waits-for.d', 'depends-on.d',
#     'depends-ms.d'), so nothing beside the description is scanned by default; the port
#     also probed "<description file>.d" unconditionally, which was dead code (its suffix
#     test compared the last three characters against the two-character ".d").
case_no_implicit_dep_dir() {
    local d="$ROOT/no-implicit"
    mkdir -p "$d/svc/s.d"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = internal\n' > "$d/svc/s"
    printf 'type = process\ncommand = /bin/sh -c "echo ran > %s"\n' "$d/victim_ran" \
            > "$d/svc/victim"
    ln -s ../victim "$d/svc/s.d/victim"

    if ! start_daemon "$d/svc" "$d/sock" "$d/log" console; then
        bad no-implicit "daemon did not come up" "$d/log"
        stop_daemon "$d/sock"
        return
    fi
    "$NEW/dinitctl" -p "$d/sock" start s > "$d/out" 2>&1
    local rc=$?
    sleep 0.4
    local ran=0 listed=0
    [ -e "$d/victim_ran" ] && ran=1
    "$NEW/dinitctl" -p "$d/sock" list 2>/dev/null | grep -q 'victim' && listed=1
    stop_daemon "$d/sock"

    if [ $rc -ne 0 ]; then
        bad no-implicit "dinitctl start failed (rc=$rc)" "$d/out"
        return
    fi
    if [ $ran -eq 1 ]; then
        bad no-implicit "s.d was scanned as a dependency directory: victim ran" "$d/out"
        return
    fi
    if [ $listed -eq 1 ]; then
        bad no-implicit "s.d was scanned as a dependency directory: victim was loaded" "$d/out"
        return
    fi
    ok no-implicit
}

# ---------------------------------------------------------------------------
# 2. A failed dependency load is a *load* error, not a description/OOM error
# ---------------------------------------------------------------------------

EXPECTED_LOAD_ERR="dinitctl: error loading service (or dependency of service).
dinitctl: try 'dinit-check <service-name>' or check log for more information."

# run_start <case> <sd> <service> : assert rc==1 and stderr == the load-error text
run_start() {
    local case_name=$1 sd=$2 svc=$3
    local d="$ROOT/$case_name"
    local out="$d/err" err="$d/errfile"
    mkdir -p "$d"
    : > "$err"

    if ! start_daemon "$sd" "$d/sock" "$d/log" console; then
        bad "$case_name" "daemon did not come up" "$d/log"
        stop_daemon "$d/sock"
        return
    fi

    "$NEW/dinitctl" -p "$d/sock" start "$svc" > "$out" 2> "$err"
    local rc=$?
    stop_daemon "$d/sock"

    if [ $rc -ne 1 ]; then
        bad "$case_name" "dinitctl exited $rc, expected 1" "$err"
        return
    fi
    if [ -s "$out" ]; then
        bad "$case_name" "dinitctl wrote to stdout" "$out"
        return
    fi
    if [ "$(cat "$err")" != "$EXPECTED_LOAD_ERR" ]; then
        bad "$case_name" "wrong error classification" "$err"
        return
    fi
    # The daemon must not claim an allocation failure for either of these.
    if grep -q "out of memory" "$d/log"; then
        bad "$case_name" "daemon reported OOM for a dependency failure" "$d/log"
        return
    fi
    ok "$case_name"
}

# 2a. dependency does not exist
case_dep_not_found() {
    local d="$ROOT/dep-not-found"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = internal\ndepends-on = does-not-exist\n' > "$d/svc/missing-dep-svc"
    run_start dep-not-found "$d/svc" missing-dep-svc
}

# 2b. "after" cycle between two dependencies of one service
case_after_cycle() {
    local d="$ROOT/after-cycle"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = internal\ndepends-on = ac1\ndepends-on = ac2\n' > "$d/svc/ac"
    printf 'type = internal\nafter = ac2\n' > "$d/svc/ac1"
    printf 'type = internal\nafter = ac1\n' > "$d/svc/ac2"
    run_start after-cycle "$d/svc" ac
}

# 2c. a service ordered before itself
case_before_self() {
    local d="$ROOT/before-self"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = internal\nbefore = before_self\n' > "$d/svc/before_self"
    run_start before-self "$d/svc" before_self
}

case_dotd_bare
case_dotd_waits_for
case_no_implicit_dep_dir
case_dep_not_found
case_after_cycle
case_before_self

echo "----"
echo "passed: $pass  failed: $fail"
if [ $fail -ne 0 ]; then
    echo "failed cases:$failed_cases"
    exit 1
fi
exit 0
