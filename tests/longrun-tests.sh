#!/bin/bash
# Long-run / race probe (host, user mode).
#
# Every scenario keeps a daemon alive with a resident service and then hammers it, sampling
# the daemon's own file-descriptor count and RSS from /proc. A leak shows up as a curve that
# keeps climbing; a stable "fds=N rss=M kB" across the whole run is what we assert.
#
#   bash tests/longrun-tests.sh [scenario ...]
#
# Scenarios: startstop, restart, cancel, readiness
#
# Environment:
#   DINIT_NEW   build directory holding dinit + dinitctl (default ./meson-glibc)
#   DINIT_REF   reference build directory; readiness compares against it when set
#   N           iterations (default 500)
set -u

NEW=${DINIT_NEW:-$PWD/meson-glibc}
REF=${DINIT_REF:-}
N=${N:-500}
WORK=${WORK:-$PWD/tests/.longrun-work}
FD_LIMIT=${FD_LIMIT:-2}        # allowed growth in open descriptors
RSS_LIMIT=${RSS_LIMIT:-4096}   # allowed growth in kB

mkdir -p "$WORK"
PASS=0
FAIL=0

say() { printf '%s\n' "$*"; }
ok()   { PASS=$((PASS+1)); say "PASS $1"; }
bad()  { FAIL=$((FAIL+1)); say "FAIL $1 ($2)"; }

# --- daemon lifecycle -------------------------------------------------------
DINIT_PID=
SOCK=

start_daemon() { # start_daemon <dir> <tag>
    local dir=$1 tag=$2
    SOCK="$WORK/$tag.sock"
    rm -f "$SOCK"
    setsid "$NEW/dinit" -d "$dir" -p "$SOCK" -u --quiet --container \
        </dev/null >"$WORK/$tag.log" 2>&1 &
    DINIT_PID=$!
    local i
    for i in $(seq 200); do [ -S "$SOCK" ] && break; sleep 0.05; done
    [ -S "$SOCK" ] || { bad "$tag" "daemon did not start"; return 1; }
    sleep 0.2
    return 0
}

wait_pid_gone() { # wait_pid_gone <pid>
    local pid=$1 i
    for i in $(seq 50); do kill -0 "$pid" 2>/dev/null || return 0; sleep 0.1; done
    kill -9 "$pid" 2>/dev/null
    return 1
}

stop_daemon() {
    timeout 5 "$NEW/dinitctl" -p "$SOCK" shutdown >/dev/null 2>&1
    wait_pid_gone "$DINIT_PID"
    wait "$DINIT_PID" 2>/dev/null
    DINIT_PID=
}

# --- sampling ---------------------------------------------------------------
FD_SAMPLES=()
RSS_SAMPLES=()

reset_samples() { FD_SAMPLES=(); RSS_SAMPLES=(); }

sample_now() {
    local fd rss
    fd=$(ls /proc/"$DINIT_PID"/fd 2>/dev/null | wc -l)
    rss=$(sed -n 's/^VmRSS:[[:space:]]*\([0-9]*\).*/\1/p' /proc/"$DINIT_PID"/status 2>/dev/null)
    FD_SAMPLES+=("$fd")
    RSS_SAMPLES+=("${rss:-0}")
}

# Fail when the descriptor count grew by more than FD_LIMIT, or RSS by more than RSS_LIMIT kB,
# between the first sample and the last one.
check_growth() { # check_growth <label>
    local label=$1
    local n=${#FD_SAMPLES[@]}
    local fd0=${FD_SAMPLES[0]} fdN=${FD_SAMPLES[n-1]}
    local rss0=${RSS_SAMPLES[0]} rssN=${RSS_SAMPLES[n-1]}
    local dfd=$((fdN - fd0)) drss=$((rssN - rss0))
    say "  $label: fds $fd0 -> $fdN (+$dfd), rss ${rss0} -> ${rssN} kB (${drss})"
    if [ "$dfd" -gt "$FD_LIMIT" ]; then
        bad "$label" "fd count grew by $dfd"
        return 1
    fi
    if [ "$drss" -gt "$RSS_LIMIT" ]; then
        bad "$label" "rss grew by ${drss} kB"
        return 1
    fi
    return 0
}

alive() { kill -0 "$DINIT_PID" 2>/dev/null; }

# --- scenarios --------------------------------------------------------------
scenario_startstop() {
    local dir="$WORK/s1"
    mkdir -p "$dir"
    printf 'type = internal\nwaits-for = keeper\n' > "$dir/boot"
    printf 'type = process\ncommand = /bin/sleep 3000\n' > "$dir/keeper"
    printf 'type = process\ncommand = /bin/sleep 0.05\n' > "$dir/p1"

    start_daemon "$dir" startstop || return
    reset_samples
    sample_now
    local i
    for i in $(seq "$N"); do
        "$NEW/dinitctl" -p "$SOCK" start p1 >/dev/null 2>&1
        "$NEW/dinitctl" -p "$SOCK" stop p1 >/dev/null 2>&1
        case $((i % 100)) in 0) sample_now ;; esac
    done
    sample_now

    local ok_run=1
    check_growth "start/stop x$N" || ok_run=0
    # nothing must be left running
    local st
    st=$("$NEW/dinitctl" -p "$SOCK" status p1 2>&1 | sed -n 's/^ *State: //p')
    [ "$st" = "STOPPED" ] || { bad "start/stop final state" "$st"; ok_run=0; }
    alive || { bad "start/stop daemon" "died"; ok_run=0; }
    [ "$ok_run" = 1 ] && ok "start/stop x$N"
    stop_daemon
}

scenario_restart() {
    local dir="$WORK/s2" target=${RESTART_TARGET:-400}
    mkdir -p "$dir"; : > "$dir/ticks"
    printf 'type = internal\nwaits-for = keeper\n' > "$dir/boot"
    printf 'type = process\ncommand = /bin/sleep 3000\n' > "$dir/keeper"
    {
        echo 'type = process'
        echo "command = /bin/sh -c \"echo x >> $dir/ticks; exit 1\""
        echo 'restart = on-failure'
        echo 'restart-limit-count = 1000000'
        echo 'restart-limit-interval = 3600'
        echo 'stop-timeout = 0'
    } > "$dir/p1"

    start_daemon "$dir" restart || return
    reset_samples
    sample_now
    "$NEW/dinitctl" -p "$SOCK" start p1 >/dev/null 2>&1 || true
    local i
    for i in $(seq 90); do
        sleep 1
        sample_now
        [ "$(wc -l < "$dir/ticks")" -ge "$target" ] && break
    done
    "$NEW/dinitctl" -p "$SOCK" stop p1 >/dev/null 2>&1 || true
    sleep 0.5
    sample_now

    local runs; runs=$(wc -l < "$dir/ticks")
    say "  restart churn: $runs runs"
    [ "$runs" -ge 100 ] || { bad "restart churn" "only $runs runs"; stop_daemon; return; }

    local ok_run=1
    check_growth "auto-restart x$runs" || ok_run=0
    alive || { bad "restart daemon" "died"; ok_run=0; }
    [ "$ok_run" = 1 ] && ok "auto-restart x$runs"
    stop_daemon
}

scenario_cancel() {
    local dir="$WORK/s3"
    mkdir -p "$dir"
    printf 'type = internal\nwaits-for = keeper\n' > "$dir/boot"
    printf 'type = process\ncommand = /bin/sleep 3000\n' > "$dir/keeper"
    printf 'type = process\ncommand = /bin/sleep 0.2\n' > "$dir/p1"
    {
        echo 'type = process'
        echo 'command = /bin/sh -c "sleep 0.01; exit 1"'
        echo 'restart = on-failure'
        echo 'restart-limit-count = 1000000'
        echo 'restart-limit-interval = 3600'
        echo 'stop-timeout = 1'
    } > "$dir/p2"

    start_daemon "$dir" cancel || return
    reset_samples
    sample_now

    # start, then stop immediately: the stop lands while the service is still starting.
    local i
    for i in $(seq "$N"); do
        "$NEW/dinitctl" -p "$SOCK" start p1 >/dev/null 2>&1
        "$NEW/dinitctl" -p "$SOCK" stop p1 >/dev/null 2>&1
        case $((i % 100)) in 0) sample_now ;; esac
    done

    # stop/start a service while it is mid-restart.
    "$NEW/dinitctl" -p "$SOCK" start p2 >/dev/null 2>&1 || true
    for i in $(seq 50); do
        sleep 0.05
        "$NEW/dinitctl" -p "$SOCK" stop p2 >/dev/null 2>&1
        "$NEW/dinitctl" -p "$SOCK" start p2 >/dev/null 2>&1 || true
    done
    "$NEW/dinitctl" -p "$SOCK" stop p2 >/dev/null 2>&1 || true
    sleep 1
    sample_now

    local ok_run=1
    check_growth "cancel-while-starting x$N" || ok_run=0
    local st1 st2
    st1=$("$NEW/dinitctl" -p "$SOCK" status p1 2>&1 | sed -n 's/^ *State: //p')
    st2=$("$NEW/dinitctl" -p "$SOCK" status p2 2>&1 | sed -n 's/^ *State: //p')
    [ "$st1" = "STOPPED" ] || { bad "cancel: p1 state" "$st1"; ok_run=0; }
    [ "${st2%% *}" = "STOPPED" ] || { bad "cancel: p2 state" "$st2"; ok_run=0; }
    alive || { bad "cancel daemon" "died"; ok_run=0; }
    [ "$ok_run" = 1 ] && ok "cancel-while-starting x$N"
    stop_daemon
}

# Readiness vs. early exit. The Reason line is inherently racy even upstream (whether SIGCHLD
# has been reaped by the time the readiness pipe reports EOF decides between
# "exited - status N" and "unknown reason"), so only the settled state is compared; the
# transcripts are printed for inspection.
run_readiness_side() { # run_readiness_side <bindir> <tag>
    local bindir=$1 tag=$2 dir
    dir="$WORK/rd-$tag"
    rm -rf "$dir"; mkdir -p "$dir"
    printf 'type = internal\nwaits-for = keeper\n' > "$dir/boot"
    printf 'type = process\ncommand = /bin/sleep 3000\n' > "$dir/keeper"
    {
        echo 'type = process'
        echo 'ready-notification = pipefd:3'
        echo 'start-timeout = 3'
        echo 'command = /bin/sh -c "exit 0"'
    } > "$dir/r1"
    {
        echo 'type = process'
        echo 'ready-notification = pipevar:RDYFD'
        echo 'start-timeout = 3'
        echo 'command = /bin/sh -c "exit 1"'
    } > "$dir/r2"

    local sock
    sock="$WORK/rd-$tag.sock"
    rm -f "$sock"
    setsid "$bindir/dinit" -d "$dir" -p "$sock" -u --quiet --container \
        </dev/null >"$WORK/rd-$tag.log" 2>&1 &
    local pid=$! i
    for i in $(seq 200); do [ -S "$sock" ] && break; sleep 0.05; done
    sleep 0.2
    local s
    for s in r1 r2; do
        timeout 8 "$bindir/dinitctl" -p "$sock" start "$s" >/dev/null 2>&1
        sleep 0.3
        printf '%s: %s\n' "$s" \
            "$("$bindir/dinitctl" -p "$sock" status "$s" 2>&1 | sed -n 's/^ *State: //p')"
        timeout 3 "$bindir/dinitctl" -p "$sock" stop "$s" >/dev/null 2>&1 || true
    done
    timeout 5 "$bindir/dinitctl" -p "$sock" shutdown >/dev/null 2>&1
    for i in $(seq 50); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
    kill -9 "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
}

scenario_readiness() {
    run_readiness_side "$NEW" new > "$WORK/rd-new.txt" 2>&1
    say "  new:"
    sed 's/^/    /' "$WORK/rd-new.txt"
    local status
    status=$(cat "$WORK/rd-new.txt")

    local bad_state=0
    case "$status" in
        *"r1: STOPPED (failed to start"*) ;;
        *) bad_state=1 ;;
    esac
    case "$status" in
        *"r2: STOPPED (failed to start; exited - status 1)"*) ;;
        *) bad_state=1 ;;
    esac
    if [ "$bad_state" = 1 ]; then
        bad "readiness" "unexpected settled state"; return
    fi

    if [ -n "$REF" ] && [ -x "$REF/dinit" ]; then
        run_readiness_side "$REF" ref > "$WORK/rd-ref.txt" 2>&1
        say "  ref:"
        sed 's/^/    /' "$WORK/rd-ref.txt"
        if ! diff -u "$WORK/rd-ref.txt" "$WORK/rd-new.txt" > "$WORK/rd.diff"; then
            bad "readiness vs ref" "see $WORK/rd.diff"; return
        fi
    fi
    ok "readiness"
}

# --- main -------------------------------------------------------------------
all="startstop restart cancel readiness"
cases=${*:-$all}
[ $# -eq 0 ] && { say "dinit long-run / race probe (N=$N)"; say "build: $NEW"; }

for c in $cases; do
    say "== $c"
    "scenario_$c"
done

say "-----"
say "$PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]