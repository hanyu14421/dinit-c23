#!/bin/bash
# Flatten the service state machine: drive (state x event) combinations that
# the ordinary start/stop sequences never reach -- a stop arriving mid-start,
# a start arriving mid-stop, a dependency failing while the dependent is still
# coming up, and a diamond whose base fails halfway.
#
# Both implementations run the same script and the normalised output is
# compared, so this measures behaviour, not internals.
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/stm
rm -rf "$ROOT"; mkdir -p "$ROOT"
. "$HERE/lib.sh"

PASS=0; FAIL=0
note() { printf '%s\n' "$*"; }

two_way() {
    local name=$1 setup=$2 body=$3
    local out="$ROOT/$name"

    for impl in ref new; do
        local bindir
        if [ "$impl" = ref ]; then bindir=$REF; else bindir=$NEW; fi

        local d="$ROOT/$name-$impl"
        mkdir -p "$d/svc"
        printf 'type = internal\n' > "$d/svc/boot"
        $setup "$d"

        local sock="$d.sock" log="$out-$impl.log"
        rm -f "$sock"
        setsid "$bindir/dinit" -d "$d/svc" -p "$sock" -u --quiet > "$log" 2>&1 < /dev/null &
        local dpid=$!
        for i in $(seq 1 40); do [ -S "$sock" ] && break; sleep 0.05; done

        $body "$bindir" "$sock" > "$out-$impl.raw" 2>&1

        kill -9 "$dpid" 2>/dev/null
        for p in $(pgrep -f "$d/svc" 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
        sleep 0.15

        norm < "$out-$impl.raw" | sed "s|$ROOT/$name-$impl|/DIR|g" > "$out-$impl.out"
    done

    if diff -u "$out-ref.out" "$out-new.out" > "$out.diff"; then
        note "PASS  $name"; PASS=$((PASS+1))
    else
        note "FAIL  $name"; FAIL=$((FAIL+1))
        sed 's/^/      /' "$out.diff" | head -20
    fi
}

# ---------------------------------------------------------------------------
# 1. SS_STARTING + stop  -> start cancelled
# ---------------------------------------------------------------------------
setup_slowstart() {
    printf 'type = scripted\ncommand = /bin/sleep 2\nstop-command = /bin/true\n' > "$1/svc/job"
}
body_startcancel() {
    local b=$1 s=$2
    $b/dinitctl -p "$s" start job > /dev/null 2>&1 &
    local bg=$!
    sleep 0.4
    echo "stop during start:"
    timeout 6 $b/dinitctl -p "$s" stop job 2>&1
    wait $bg 2>/dev/null
    echo "status after:"
    $b/dinitctl -p "$s" status job 2>&1
}

# ---------------------------------------------------------------------------
# 2. SS_STOPPING + start -> stop cancelled
# ---------------------------------------------------------------------------
setup_slowstop() {
    printf 'type = scripted\ncommand = /bin/true\nstop-command = /bin/sleep 2\n' > "$1/svc/job"
}
body_stopcancel() {
    local b=$1 s=$2
    $b/dinitctl -p "$s" start job > /dev/null 2>&1
    $b/dinitctl -p "$s" stop job > /dev/null 2>&1 &
    local bg=$!
    sleep 0.4
    echo "start during stop:"
    timeout 6 $b/dinitctl -p "$s" start job 2>&1
    wait $bg 2>/dev/null
    echo "status after:"
    $b/dinitctl -p "$s" status job 2>&1
}

# ---------------------------------------------------------------------------
# 3. dependency fails while dependent waits -> FAILEDSTART
# ---------------------------------------------------------------------------
setup_depfail() {
    printf 'type = process\ncommand = /nonexistent/prog\n' > "$1/svc/bad"
    printf 'type = internal\ndepends-on = bad\n' > "$1/svc/top"
}
body_depfail() {
    local b=$1 s=$2
    echo "start top:"
    timeout 8 $b/dinitctl -p "$s" start top 2>&1
    echo "status top:"
    $b/dinitctl -p "$s" status top 2>&1
    echo "status bad:"
    $b/dinitctl -p "$s" status bad 2>&1
}

# ---------------------------------------------------------------------------
# 4. diamond, base fails halfway -> both branches roll back
# ---------------------------------------------------------------------------
setup_diamond() {
    printf 'type = process\ncommand = /nonexistent/prog\n' > "$1/svc/base"
    printf 'type = internal\ndepends-on = base\n' > "$1/svc/left"
    printf 'type = internal\ndepends-on = base\n' > "$1/svc/right"
    printf 'type = internal\ndepends-on = left right\n' > "$1/svc/top"
}
body_diamond() {
    local b=$1 s=$2
    echo "start top:"
    timeout 8 $b/dinitctl -p "$s" start top 2>&1
    echo "status:"
    for svc in top left right base; do $b/dinitctl -p "$s" status $svc 2>&1; done
    echo "stop top:"
    timeout 6 $b/dinitctl -p "$s" stop top 2>&1
    echo "status after stop:"
    for svc in top left right base; do $b/dinitctl -p "$s" status $svc 2>&1; done
}

# ---------------------------------------------------------------------------
# 5. restart requested while the service is still starting
# ---------------------------------------------------------------------------
setup_restartmid() {
    printf 'type = scripted\ncommand = /bin/sleep 2\nstop-command = /bin/true\n' > "$1/svc/job"
}
body_restartmid() {
    local b=$1 s=$2
    $b/dinitctl -p "$s" start job > /dev/null 2>&1 &
    local bg=$!
    sleep 0.4
    echo "restart during start:"
    timeout 8 $b/dinitctl -p "$s" restart job 2>&1
    wait $bg 2>/dev/null
    echo "status after:"
    $b/dinitctl -p "$s" status job 2>&1
}

# ---------------------------------------------------------------------------
# 6. stop while a dependent is still starting
# ---------------------------------------------------------------------------
setup_stop_dependent() {
    printf 'type = scripted\ncommand = /bin/sleep 2\nstop-command = /bin/true\n' > "$1/svc/slow"
    printf 'type = internal\ndepends-on = slow\n' > "$1/svc/top"
}
body_stop_dependent() {
    local b=$1 s=$2
    $b/dinitctl -p "$s" start top > /dev/null 2>&1 &
    local bg=$!
    sleep 0.4
    echo "stop top while slow is starting:"
    timeout 8 $b/dinitctl -p "$s" stop top 2>&1
    wait $bg 2>/dev/null
    echo "status:"
    for svc in top slow; do $b/dinitctl -p "$s" status $svc 2>&1; done
}

two_way start-cancel      setup_slowstart     body_startcancel
two_way stop-cancel       setup_slowstop      body_stopcancel
two_way dep-fail          setup_depfail       body_depfail
two_way diamond-fail      setup_diamond       body_diamond
two_way restart-mid-start setup_restartmid    body_restartmid
two_way stop-dependent    setup_stop_dependent body_stop_dependent

echo
echo "==== $PASS passed, $FAIL failed ===="
[ "$FAIL" -eq 0 ]