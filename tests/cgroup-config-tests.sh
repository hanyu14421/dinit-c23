#!/bin/bash
# run-in-cgroup: the configured value means one thing, and the daemon must not guess twice.
#
# Case 1: a value with a ".." component is refused when the description is read, not silently
# accepted at cgroup entry and then skipped by the cgroup-wide kill.
#
# Case 2: a running service cannot have its run-in-cgroup changed by an in-place reload. The
# process tree is already in the old group, so the force-stop cleanup would look in the new one
# and leave behind whatever escaped the process group. A stopped service may change it: there is
# no process tree to leave behind.
#
# The cgroup hierarchy itself is not touched here: case 1 is description parsing, case 2 is the
# reload check, and both run before any cgroup is entered. That keeps the test usable on a host
# with a read-only or absent cgroup hierarchy, which is where it is most likely to be run.
#
# SPDX-License-Identifier: 0BSD
# Copyright (c) 2026 hanyu14421.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
NEW=${DINIT_NEW:-$HERE/../build}
ROOT=${ROOT:-$HERE/cgroup-config-out}
rm -rf "$ROOT"
mkdir -p "$ROOT"

PASS=0
FAIL=0
ok() { printf 'PASS  %s\n' "$1"; PASS=$((PASS + 1)); }
bad() { printf 'FAIL  %s (%s)\n' "$1" "$2"; FAIL=$((FAIL + 1)); }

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
    sleep 0.1
}

ctl() { timeout 6 "$NEW/dinitctl" -p "$SOCK" "$@" 2>&1; }

# ---------------------------------------------------------------- case 1
case_dotdot_refused() {
    local d="$ROOT/descr"
    mkdir -p "$d/svc"

    printf 'type = process\ncommand = /bin/true\nrun-in-cgroup = ../escape\n' > "$d/svc/bad"
    local out
    out=$("$NEW/dinit-check" -d "$d/svc" bad 2>&1)
    case "$out" in
    *"..' component"*)
        ;;
    *)
        bad dotdot-refused "a '..' value was not refused: $out"
        return
        ;;
    esac

    # The two spellings that are legal must stay legal: a plain relative name, an absolute one,
    # and a name that merely contains dots.
    printf 'type = process\ncommand = /bin/true\nrun-in-cgroup = work\n' > "$d/svc/rel"
    printf 'type = process\ncommand = /bin/true\nrun-in-cgroup = /work/sub\n' > "$d/svc/abs"
    printf 'type = process\ncommand = /bin/true\nrun-in-cgroup = a..b\n' > "$d/svc/dots"
    local r a dots
    r=$("$NEW/dinit-check" -d "$d/svc" rel 2>&1)
    a=$("$NEW/dinit-check" -d "$d/svc" abs 2>&1)
    dots=$("$NEW/dinit-check" -d "$d/svc" dots 2>&1)
    case "$r$a$dots" in
    *"..' component"*)
        bad dotdot-refused "a legal value was refused: rel='$r' abs='$a' dots='$dots'"
        ;;
    *)
        ok dotdot-refused
        ;;
    esac
}

# ---------------------------------------------------------------- case 2
case_reload_policy() {
    local d="$ROOT/reload"
    if ! start_daemon "$d"; then bad cgroup-reload "daemon did not come up"; return; fi

    printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/svc"
    ctl start svc > /dev/null
    sleep 0.5

    local out
    # 2a: adding the setting to a running service is refused.
    printf 'type = process\ncommand = /bin/sleep 300\nrun-in-cgroup = work\n' > "$d/svc/svc"
    out=$(ctl reload svc)
    case "$out" in
    *could\ not\ reload*) ;;
    *)
        bad cgroup-reload "a running service accepted a new cgroup: $out"
        stop_daemon "$d"
        return
        ;;
    esac

    # 2b: so is removing it again, which would disable the force-stop cleanup.
    ctl stop svc > /dev/null
    printf 'type = process\ncommand = /bin/sleep 300\nrun-in-cgroup = work\n' > "$d/svc/svc"
    out=$(ctl reload svc)
    case "$out" in
    *could\ not\ reload*)
        bad cgroup-reload "a stopped service could not change its cgroup: $out"
        stop_daemon "$d"
        return
        ;;
    esac
    local stopped_out
    printf 'type = process\ncommand = /bin/sleep 300\nrun-in-cgroup = other\n' > "$d/svc/svc"
    stopped_out=$(ctl reload svc)
    case "$stopped_out" in
    *could\ not\ reload*)
        bad cgroup-reload "a stopped service could not change its cgroup again: $stopped_out"
        stop_daemon "$d"
        return
        ;;
    esac

    ok cgroup-reload
    stop_daemon "$d"
}

case_dotdot_refused
case_reload_policy

printf '\n%s passed, %s failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
