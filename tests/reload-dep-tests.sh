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
# Case 3: a reload that changes the record type of a stopped service replaces the record and
# moves the old one's links onto it, so dependents keep working; a replacement whose description
# does not load leaves the old record, and its command, in place.
#
# These are observed through dinitctl and the daemon log only: a dependency's kind cannot be
# printed, but it can be removed by name, so the surviving edges identify themselves.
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
    setsid "$NEW/dinit" -d "$d/svc" -p "$SOCK" -u > "$d.log" 2>&1 < /dev/null &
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

# ---------------------------------------------------------------- case 3
# A reload that changes the record type of a stopped service replaces the record: the new one
# takes over the old one's links, so the services that depended on it keep working. The record
# layout is fixed by the type, so the old record cannot be mutated in place; upstream loads a new
# record and moves the links across.
#
# A replacement that does not load must leave the old record untouched: a refused reload may not
# make the service vanish, drop the edges that point at it, or lose its command.
case_type_change() {
    local d="$ROOT/typeswitch"
    if ! start_daemon "$d"; then bad type-switch "daemon did not come up"; return; fi

    svc_file "" "$d/svc/svc"
    printf 'type = internal\ndepends-on = svc\n' > "$d/svc/user"
    ctl start user > /dev/null
    sleep 0.6
    ctl stop user > /dev/null
    ctl stop svc > /dev/null
    sleep 0.8

    local out started listing

    # 3a: the change is accepted and the dependent keeps its edge.
    printf 'type = internal\n' > "$d/svc/svc"
    out=$(ctl reload svc)
    case "$out" in
    *could\ not\ reload*)
        bad type-switch "reload refused: $out"
        stop_daemon "$d"
        return
        ;;
    esac
    started=$(ctl start user)
    listing=$(ctl list)
    case "$started" in
    *started*) ;;
    *)
        bad type-switch "dependent could not start after the replacement: $started"
        stop_daemon "$d"
        return
        ;;
    esac
    case "$listing" in
    *user*) ;;
    *)
        bad type-switch "dependent missing from the list after the replacement: $listing"
        stop_daemon "$d"
        return
        ;;
    esac
    ctl stop user > /dev/null
    ctl stop svc > /dev/null
    sleep 0.8

    # 3b: the reverse change is accepted too, so the record is a process record again.
    printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/svc"
    out=$(ctl reload svc)
    case "$out" in
    *could\ not\ reload*)
        bad type-switch "reload back to process refused: $out"
        stop_daemon "$d"
        return
        ;;
    esac
    ctl start svc > /dev/null
    sleep 0.4
    ctl stop svc > /dev/null
    sleep 0.8

    # 3c: a replacement whose description does not load restores the old record, which still runs
    # its old command, so the dependent can start again.
    printf 'type = scripted\nbogus-setting = 1\ncommand = /bin/echo x\n' > "$d/svc/svc"
    out=$(ctl reload svc)
    case "$out" in
    *could\ not\ reload*) ;;
    *)
        bad type-switch "replacement with a bad description accepted: $out"
        stop_daemon "$d"
        return
        ;;
    esac
    started=$(ctl start user)
    listing=$(ctl list)
    case "$started" in
    *started*) ;;
    *)
        bad type-switch "dependent could not start after the refused replacement: $started"
        stop_daemon "$d"
        return
        ;;
    esac
    case "$listing" in
    *"svc (pid:"*) ok type-switch ;;
    *) bad type-switch "old record lost its command: $listing" ;;
    esac
    stop_daemon "$d"
}

case_dep_kind_change
case_reload_cycle
case_type_change

printf '\n%s passed, %s failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
