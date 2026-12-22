#!/bin/bash
# dinitctl enable/disable tests.
#
# enable/disable is the only dinitctl command that both edits the file system *and* has to
# talk to the running daemon: the waits-for.d symlink is what a future boot reads, but the
# live service record has to learn the dependency too, otherwise "dinitctl enable" looks
# successful and has no effect until the next reload. Neither the file side nor the protocol
# side is visible in any other suite.
#
# Cases marked "propagates" are checked behaviourally: after enabling, starting 'boot' must
# actually start the newly enabled service.
#
#   usage: bash tests/dinitctl-enable-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default build/glibc), DINIT_REF (reference bindir,
#          optional: exit statuses are then compared side by side)

set -u

HERE=$(dirname "$0")
ROOT="$HERE/dinitctl-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
REF=${DINIT_REF:-}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS enable/$1"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL enable/$1: $2"
    [ -n "$VERBOSE" ] && [ -n "${3:-}" ] && sed -e 's/^/    /' "$3"
}

# A service directory with 'boot' (internal, waits-for.d = wf.d) and two process services.
make_dirs() {
    local d=$1
    rm -rf "$d"
    mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/svc1"
}

start_daemon() {
    local d=$1 bindir=$2
    setsid "$bindir/dinit" -d "$d/svc" -p "$d/sock" > "$d/log" 2>&1 < /dev/null &
    DAEMON_PID=$!
    for _ in $(seq 1 60); do [ -S "$d/sock" ] && return 0; sleep 0.05; done
    return 1
}

stop_daemon() {
    local d=$1 bindir=$2
    "$bindir/dinitctl" -p "$d/sock" shutdown > /dev/null 2>&1
    for _ in $(seq 1 40); do kill -0 "$DAEMON_PID" 2>/dev/null || break; sleep 0.05; done
    kill -9 "$DAEMON_PID" 2>/dev/null
    wait "$DAEMON_PID" 2>/dev/null
}

# ---------------------------------------------------------------------------
# 1. online enable must reach the running daemon, not just the directory
# ---------------------------------------------------------------------------
case_online_propagates() {
    local d="$ROOT/online"
    make_dirs "$d"
    start_daemon "$d" "$NEW" || { bad online-propagates "daemon did not come up"; return; }

    local out rc state
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable foo 2>&1); rc=$?
    if [ $rc -ne 0 ]; then
        bad online-propagates "enable exited $rc" <<< "$out"; return
    fi
    if [ ! -L "$d/svc/wf.d/foo" ]; then
        bad online-propagates "waits-for.d/foo link was not created"; return
    fi

    # The point of the case: boot is already started, so only the control protocol can make
    # the daemon start the new dependency.
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    for _ in $(seq 1 40); do
        "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && break
        sleep 0.05
    done
    state=$("$NEW/dinitctl" -p "$d/sock" is-started foo 2>&1); rc=$?

    stop_daemon "$d" "$NEW"
    if [ $rc -eq 0 ]; then ok online-propagates
    else bad online-propagates "enabled dependency never started (is-started foo: $state)"; fi
}

# ---------------------------------------------------------------------------
# 2. --offline must only touch the directory (documented difference in behaviour)
# ---------------------------------------------------------------------------
case_offline_does_not_propagate() {
    local d="$ROOT/offline"
    make_dirs "$d"
    start_daemon "$d" "$NEW" || { bad offline-no-propagate "daemon did not come up"; return; }

    local rc
    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then bad offline-no-propagate "offline enable exited $rc"; stop_daemon "$d" "$NEW"; return; fi
    if [ ! -L "$d/svc/wf.d/foo" ]; then bad offline-no-propagate "link was not created"; stop_daemon "$d" "$NEW"; return; fi

    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    sleep 0.2
    "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1; rc=$?
    stop_daemon "$d" "$NEW"
    # The daemon only learns about the dependency on the next load, so foo must still be down.
    if [ $rc -ne 0 ]; then ok offline-no-propagate
    else bad offline-no-propagate "--offline enable reached the daemon (it must not)"; fi
}

# ---------------------------------------------------------------------------
# 3. disable removes the link; online disable also survives the daemon reply
# ---------------------------------------------------------------------------
case_disable() {
    local d="$ROOT/disable"
    make_dirs "$d"
    : > "$d/svc/wf.d/foo"
    start_daemon "$d" "$NEW" || { bad disable "daemon did not come up"; return; }

    local rc
    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then bad disable "disable exited $rc"; stop_daemon "$d" "$NEW"; return; fi
    if [ -e "$d/svc/wf.d/foo" ] || [ -L "$d/svc/wf.d/foo" ]; then
        bad disable "dependency entry still exists"; stop_daemon "$d" "$NEW"; return
    fi
    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo > /dev/null 2>&1; rc=$?
    stop_daemon "$d" "$NEW"
    if [ $rc -eq 0 ]; then bad disable "disabling a non-enabled service succeeded"
    else ok disable; fi
}

# ---------------------------------------------------------------------------
# 4. "name@arg": the entry carries the argument, the target must not
# ---------------------------------------------------------------------------
case_service_arg() {
    local d="$ROOT/arg"
    make_dirs "$d"
    "$NEW/dinitctl" -d "$d/svc" --offline enable 'svc1@hello' > /dev/null 2>&1 || {
        bad service-arg "enable svc1@hello failed"; return; }

    if [ ! -L "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg "entry name lost the argument"; return
    fi
    # The target is cosmetic to dinit, but a target naming "svc1@hello" would be a dangling
    # link: the argument is not part of the description file name.
    if [ ! -e "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg "link target does not resolve to the description file ($(readlink "$d/svc/wf.d/svc1@hello"))"
        return
    fi
    ok service-arg
}

# ---------------------------------------------------------------------------
# 5. refusals: fixed dependency, missing waits-for.d, over-long name
# ---------------------------------------------------------------------------
case_refusals() {
    local d="$ROOT/refuse"
    local rc

    # fixed dependency already present -> enable is meaningless
    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\nwaits-for = foo\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    "$NEW/dinitctl" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -eq 0 ] || [ -L "$d/svc/wf.d/foo" ]; then
        bad refuse-fixed-dep "enable with a fixed dependency exited $rc"; return
    fi

    # no waits-for.d in the 'from' service -> nowhere to put the link
    rm -rf "$d"; mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    "$NEW/dinitctl" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -eq 0 ]; then bad refuse-no-waits-for-d "enable without waits-for.d exited 0"; return; fi

    # over-long service name: refuse, and leave no (silently truncated) entry behind
    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    local long
    long=$(printf 'x%.0s' $(seq 1 4000))
    printf 'type = process\ncommand = /bin/true\n' 2>/dev/null > "$d/svc/$long"
    "$NEW/dinitctl" -d "$d/svc" --offline enable "$long" > /dev/null 2>&1; rc=$?
    if [ $rc -eq 0 ]; then bad refuse-long-name "over-long name was accepted"; return; fi
    if [ -n "$(ls -A "$d/svc/wf.d")" ]; then
        bad refuse-long-name "a truncated dependency entry was left behind"; return
    fi

    ok refusals
}

# ---------------------------------------------------------------------------
# 6. exit status parity with the reference build (skipped without DINIT_REF)
# ---------------------------------------------------------------------------
case_ref_parity() {
    [ -n "$REF" ] || return 0
    local d="$ROOT/parity"
    local impl bindir rc_ref rc_new

    parity_one() {
        local label=$1; shift
        local out_ref out_new
        make_dirs "$ROOT/par-$label"
        out_ref=$("$REF/dinitctl" -d "$ROOT/par-$label/svc" "$@" 2>&1); rc_ref=$?
        make_dirs "$ROOT/par-$label"
        out_new=$("$NEW/dinitctl" -d "$ROOT/par-$label/svc" "$@" 2>&1); rc_new=$?
        if [ $rc_ref -ne $rc_new ]; then
            bad "parity-$label" "exit status ref=$rc_ref new=$rc_new"
            return 1
        fi
        return 0
    }

    parity_one enable --offline enable foo || return
    parity_one arg --offline enable 'svc1@hello' || return
    parity_one again --offline disable foo || return
    ok parity
}

case_online_propagates
case_offline_does_not_propagate
case_disable
case_service_arg
case_refusals
case_ref_parity

echo "----"
echo "passed: $pass  failed: $fail"
[ -n "$failed_cases" ] && echo "failed cases:$failed_cases"
[ "$fail" -eq 0 ]
