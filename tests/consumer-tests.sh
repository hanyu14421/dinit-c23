#!/bin/bash
# Loading a service that reads another service's output (`consumer-of`).
#
# Case 1: the target has to actually produce an output pipe. A process service without
# `log-type = pipe` has none, so reading from it used to be accepted and then failed at
# run time with a bogus descriptor. The check only applies to a producer that is loaded:
# declaring 'consumer-of' does not load the producer (upstream defers through a placeholder),
# so there is nothing to inspect yet - case 3 covers that path and shows the link is kept.
#
# Case 2: an output pipe has a single reading end. A second consumer used to be accepted,
# and both processes then raced over the same descriptors.
#
# Case 3: a consumer may be loaded before its producer exists. The link has to survive as a
# placeholder record that is adopted when the producer is eventually loaded; it used to be
# dropped silently, leaving the consumer with no input. This case covers the create, start and
# adopt sequence; it does not pin down the descriptor lookup itself, because a lookup that
# reads the wrong field only fails when that field happens to hold a live-looking value.
#
# SPDX-License-Identifier: 0BSD
# Copyright (c) 2026 hanyu14421.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
NEW=${DINIT_NEW:-$HERE/../build}
ROOT=${ROOT:-$HERE/consumer-out}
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

# ---------------------------------------------------------------- case 1
case_producer_needs_pipe() {
    local d="$ROOT/nopipe"
    if ! start_daemon "$d"; then bad consumer-pipe "daemon did not come up"; return; fi

    printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/plain"
    printf 'type = process\ncommand = /bin/cat\nconsumer-of = plain\n' > "$d/svc/reader"
    local out warm
    warm=$(ctl start plain)
    if [ "${warm#*started}" = "$warm" ]; then
        bad consumer-pipe "producer did not start: $warm"
        stop_daemon "$d"
        return
    fi
    out=$(ctl start reader)
    if grep -q 'does not provide an output pipe' "$d.log"; then
        ok consumer-pipe
    else
        bad consumer-pipe "accepted: $out"
    fi
    stop_daemon "$d"
}

# ---------------------------------------------------------------- case 2
case_single_consumer() {
    local d="$ROOT/exclusive"
    if ! start_daemon "$d"; then bad consumer-exclusive "daemon did not come up"; return; fi

    printf 'type = process\ncommand = /bin/sh -c "sleep 300"\nlog-type = pipe\n' > "$d/svc/src"
    printf 'type = process\ncommand = /bin/cat\nconsumer-of = src\n' > "$d/svc/one"
    printf 'type = process\ncommand = /bin/cat\nconsumer-of = src\n' > "$d/svc/two"

    local first second
    first=$(ctl start one)
    second=$(ctl start two)
    if [ "${first#*started}" != "$first" ] && grep -q 'already read by another service' "$d.log"; then
        ok consumer-exclusive
    else
        bad consumer-exclusive "first='$first' second='$second'"
    fi
    stop_daemon "$d"
}

# ---------------------------------------------------------------- case 3
case_placeholder_survives() {
    local d="$ROOT/placeholder"
    if ! start_daemon "$d"; then bad consumer-placeholder "daemon did not come up"; return; fi

    printf 'type = process\ncommand = /bin/sh -c "echo hi; sleep 300"\nlog-type = pipe\n' > "$d/svc/prod"
    printf 'type = process\ncommand = /bin/sh -c "cat > %s; sleep 300"\nconsumer-of = prod\n' "$d/marker" > "$d/svc/reader"

    local out
    out=$(ctl start reader)
    if [ "${out#*started}" = "$out" ]; then
        bad consumer-placeholder "consumer did not start: $out"
        stop_daemon "$d"
        return
    fi

    # The producer is not loaded by the consumer's description: it is a placeholder, which
    # 'list' does not show (as upstream). What matters is that the link is still there, and
    # the check below proves it end to end by watching data flow through it.
    local listing line
    listing=$(ctl list)
    line=$(printf '%s\n' "$listing" | grep -E '(^|[[:space:]])prod( |$)')
    if [ -n "$line" ]; then
        bad consumer-placeholder "consumer loaded the producer: '$line'"
        stop_daemon "$d"
        return
    fi

    # Loading the real description adopts the placeholder, and the consumer - already running,
    # with its stdin bound to the placeholder's pipe - starts receiving the producer's output.
    out=$(ctl start prod)
    if [ "${out#*started}" = "$out" ]; then
        bad consumer-placeholder "producer did not start: '$out'"
        stop_daemon "$d"
        return
    fi
    local i
    for i in $(seq 1 40); do
        [ -s "$d/marker" ] && break
        sleep 0.1
    done
    if [ "$(cat "$d/marker" 2> /dev/null)" = "hi" ]; then
        ok consumer-placeholder
    else
        bad consumer-placeholder "data did not reach the consumer: '$(cat "$d/marker" 2> /dev/null)'"
    fi
    stop_daemon "$d"
}

case_producer_needs_pipe
case_single_consumer
case_placeholder_survives

printf '\n%s passed, %s failed\n' "$PASS" "$FAIL"
[ "$FAIL" -eq 0 ]
