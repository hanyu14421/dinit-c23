#!/bin/bash
# In-place reload of a service's dependencies.
#
# Case 1: changing the kind of dependency on an unchanged target replaces the old edge. The
# cleanup phase used to treat an old edge as retained whenever the new description mentioned the
# same target, ignoring the type, so a reload from `depends-on = run` to `depends-ms = run` left
# the regular edge in place next to the new milestone one and the service kept behaving as if the
# old declaration were still there.
#
# Case 2: a reload that would close a cycle is refused before it commits anything. The cycle
# check originally lived only on the fresh-load path, so the reload path could add the closing
# edge and report success.
#
# Both are observed through dinitctl only: a dependency's kind cannot be printed, but it can be
# removed by name, so the surviving edges identify themselves.
#
# SPDX-License-Identifier: 0BSD
# Copyright (c) 2026 hanyu14421.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
NEW=${DINIT_NEW:-$HERE/../build}
ROOT=${ROOT:-$HERE/reload-dep-out}
rm -rf "$ROOT"
mkdir -p "$ROOT"

PASS=0
FAIL=0
ok() { printf 'PASS  %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf 'FAIL  %s (%s)\n' "$1" "$2"; FAIL=$((FAIL + 1)); }

# start_daemon <dir>: sets SOCK and DPID.
start_daemon() {
    local d=$1
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    SOCK="$d.sock"
    rm -f "$SOCK"
    setsid "$NEW/dinit" -d "$d/svc" -p "$SOCK" -u --quiet > "$d.log" 2>&1 < /dev/null &
    DPID=$!
    disown "$DPID" 2>/dev/null
    local i
    for i in $(seq 1 60); do
        [ -S "$SOCK" ] && return 0
        sleep 0.05
    done
    return 1
}

stop_daemon() {
    local d=$1
    kill -9 "$DPID" 2>/dev/null
    pkill -f "$d/svc" 2>/dev/null
    sleep 0.1
}

ctl() { timeout 6 "$NEW/dinitctl" -p "$SOCK" "$@" 2>&1; }

# A service that runs long enough to stay started for the duration of a case.
svc_file() {
    printf 'type = process\ncommand = /bin/sleep 300\n%s\n' "$1" > "$2"
}

# ---------------------------------------------------------------- case 1
case_dep_kind_change() {
    local d="$ROOT/depkind"
    if ! start_daemon "$d"; then bad dep-kind "daemon did not come up"; return; fi

    svc_file "" "$d/svc/run"
    svc_file "depends-on = run" "$d/svc/svc"
    ctl start svc > /dev/null
    sleep 0.5
    ctl stop svc > /dev/null
    sleep 0.8

    svc_file "depends-ms = run" "$d/svc/svc"
    local out
    out=$(ctl reload svc)
    case "$out" in
    *reloaded*) ;;
    *)
        bad dep-kind "reload refused: $out"
        stop_daemon "$d"
        return
        ;;
    esac

    local reg ms
    reg=$(ctl rm-dep regular svc run)
    ms=$(ctl rm-dep milestone svc run)
    if [ "${reg#*no such dependency}" != "$reg" ] && [ "${ms#*removed}" != "$ms" ]; then
        ok dep-kind
    else
        bad dep-kind "regular='$reg' milestone='$ms'"
    fi
    stop_daemon "$d"
}

# ---------------------------------------------------------------- case 2
case_reload_cycle() {
    local d="$ROOT/relcycle"
    if ! start_daemon "$d"; then bad reload-cycle "daemon did not come up"; return; fi

    svc_file "" "$d/svc/y"
    svc_file "depends-on = y" "$d/svc/x"
    ctl start x > /dev/null
    sleep 0.6
    ctl stop x > /dev/null
    sleep 0.8

    # y would now depend on the service that already depends on y.
    svc_file "depends-on = x" "$d/svc/y"
    local out
    out=$(ctl reload y)
    if [ "${out#*could not reload}" != "$out" ]; then
        ok reload-cycle
    else
        bad reload-cycle "reload accepted: $out"
    fi
    stop_daemon "$d"
}

case_dep_kind_change
case_reload_cycle

printf '\n%s passed, %s failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
