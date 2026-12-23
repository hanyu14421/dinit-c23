#!/bin/bash
# Orphans of a double-forking service must be reaped.
#
# dinit marks itself a subreaper (prctl(PR_SET_CHILD_SUBREAPER) in src/daemon/dinit.c, as
# upstream does), so when a service double-forks -- the normal way a daemon detaches -- the
# grandchild re-parents to dinit rather than to the real PID 1. That grandchild is now dinit's
# child, but no child watcher was ever registered for it, because the service that owned it has
# already exited.
#
# The port used to reap only the pids it had watchers for (waitid(P_PID, ...) per entry), so such
# an orphan was never reaped: it stayed a zombie for the whole life of the daemon, one per start
# of every daemonising service. Upstream's loop reaps with waitid(P_ALL, ...) for this reason
# (dasynq/childproc.h), which is what the loop does now.
#
# This test drives the real daemon: a service whose command double-forks a long sleeper, then
# checks (a) that the sleeper really did re-parent to dinit -- otherwise the case would be
# vacuous -- and (b) that once it exits, no zombie entry is left behind. Repeat the start a few
# times: with the defect, zombies accumulate; without it, the count stays at zero.
#
#   usage: bash tests/orphan-reap-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default ../meson-glibc)

set -u

HERE=$(dirname "$0")
ROOT="$(cd "$HERE" && pwd)/orphan-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS orphan/$1"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL orphan/$1: $2"
    [ -n "$VERBOSE" ] && [ -n "${3:-}" ] && sed -e 's/^/    /' "$3"
}

[ -x "$NEW/dinit" ] || { echo "SKIP orphan: no dinit in $NEW"; exit 77; }
[ -x "$NEW/dinitctl" ] || { echo "SKIP orphan: no dinitctl in $NEW"; exit 77; }
# The assertions need /proc/<pid>/stat. The faster /proc/<pid>/task/<pid>/children file is not
# guaranteed to exist -- several Android kernels are built without CONFIG_PROC_CHILDREN -- so
# children_of() falls back to scanning ppid out of every stat file rather than skipping.
[ -r /proc/self/stat ] || { echo "SKIP orphan: no /proc/<pid>/stat"; exit 77; }

rm -rf "$ROOT"
mkdir -p "$ROOT"

DINIT_PID=""

start_daemon() {
    local sd=$1 sock=$2 log=$3
    "$NEW/dinit" -u -d "$sd" -p "$sock" -q > "$log" 2>&1 &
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

# Direct children of $1, one pid per line.
children_of() {
    local pid=$1 f="/proc/$1/task/$1/children"
    if [ -r "$f" ]; then
        tr ' ' '\n' < "$f" | grep -E '^[0-9]+$'
        return
    fi
    # Fallback for kernels without CONFIG_PROC_CHILDREN: read ppid (field 4) out of each
    # /proc/<pid>/stat. The comm field is parenthesised and may contain spaces and parentheses,
    # so the prefix through the *last* ')' is stripped before the fields are split.
    local d p ppid
    for d in /proc/[0-9]*; do
        p=${d#/proc/}
        ppid=$(sed -e 's/^.*) //' "$d/stat" 2>/dev/null | cut -d' ' -f2)
        [ "$ppid" = "$pid" ] && echo "$p"
    done
}

# State of a process ("Z" for zombie), empty when it no longer exists.
proc_state() {
    sed -e 's/^.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1
}

# Comm of a process, empty when gone.
proc_comm() {
    cat "/proc/$1/comm" 2>/dev/null
}

# ---------------------------------------------------------------- 1. one daemonising start
# `( sleep 30 & )` is a literal double fork: the subshell backgrounds the sleeper and exits, the
# shell exits, and the sleeper's parent is gone. It re-parents to the nearest subreaper, dinit.
case_orphan_is_reaped() {
    local name=reap-one
    local d="$ROOT/$name"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sh -c "( sleep 30 & )"\n' > "$d/svc/daemonizer"

    start_daemon "$d/svc" "$d/sock" "$d/log" || {
        bad "$name" "daemon did not come up" "$d/log"
        stop_daemon "$d/sock"
        return
    }

    # Start the service: it forks the sleeper and exits at once, so the sleeper is orphaned.
    "$NEW/dinitctl" -p "$d/sock" start daemonizer > /dev/null 2>&1

    # The sleeper has to appear as dinit's own child; that is the whole premise.
    local sleeper="" i
    for i in $(seq 1 100); do
        local c
        for c in $(children_of "$DINIT_PID"); do
            if [ "$(proc_comm "$c")" = "sleep" ]; then sleeper=$c; break; fi
        done
        [ -n "$sleeper" ] && break
        sleep 0.05
    done
    if [ -z "$sleeper" ]; then
        bad "$name" "the sleeper never became a child of dinit: PR_SET_CHILD_SUBREAPER is not in effect" "$d/log"
        stop_daemon "$d/sock"
        return
    fi

    # Kill it and give the loop a moment. If it is not reaped it stays a zombie, and a zombie is
    # still a child: /proc/<pid> exists with state Z.
    kill -KILL "$sleeper" 2>/dev/null
    local state=""
    for i in $(seq 1 100); do
        sleep 0.02
        state=$(proc_state "$sleeper")
        [ -z "$state" ] && break
    done
    if [ -n "$state" ]; then
        bad "$name" "orphan $sleeper left behind in state '$state' (Z means never reaped)" "$d/log"
        kill -KILL "$sleeper" 2>/dev/null
        stop_daemon "$d/sock"
        return
    fi
    stop_daemon "$d/sock"
    ok "$name"
}

# ---------------------------------------------------------------- 2. repeated starts do not accumulate
case_no_zombie_accumulation() {
    local name=reap-many
    local d="$ROOT/$name"
    local n=10
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sh -c "( sleep 30 & )"\n' > "$d/svc/daemonizer"

    start_daemon "$d/svc" "$d/sock" "$d/log" || {
        bad "$name" "daemon did not come up" "$d/log"
        stop_daemon "$d/sock"
        return
    }

    local i
    for i in $(seq 1 "$n"); do
        "$NEW/dinitctl" -p "$d/sock" start daemonizer > /dev/null 2>&1
        # Let the service's own process exit so it is restartable.
        sleep 0.05
    done

    # Every sleeper is dinit's child. Count the ones that are already zombies, then kill the rest
    # and count again: after reaping, the zombie count must be zero in both readings.
    local zombies_before zombies_after c state
    zombies_before=0
    local sleepers=""
    for c in $(children_of "$DINIT_PID"); do
        case "$(proc_comm "$c")" in
            sleep) sleepers="$sleepers $c"
                   [ "$(proc_state "$c")" = "Z" ] && zombies_before=$((zombies_before + 1)) ;;
        esac
    done
    if [ -z "$sleepers" ]; then
        bad "$name" "$n starts produced no dinit-owned sleeper: nothing was exercised" "$d/log"
        stop_daemon "$d/sock"
        return
    fi
    for c in $sleepers; do kill -KILL "$c" 2>/dev/null; done
    for i in $(seq 1 100); do
        zombies_after=0
        for c in $(children_of "$DINIT_PID"); do
            [ "$(proc_state "$c")" = "Z" ] && zombies_after=$((zombies_after + 1))
        done
        [ "$zombies_after" = 0 ] && break
        sleep 0.02
    done
    stop_daemon "$d/sock"

    if [ "$zombies_before" != 0 ]; then
        bad "$name" "$zombies_before zombie(s) among dinit's children after $n starts" "$d/log"
        return
    fi
    if [ "$zombies_after" != 0 ]; then
        bad "$name" "$zombies_after zombie(s) left after the orphans exited out of $n starts" "$d/log"
        return
    fi
    ok "$name"
}

# ---------------------------------------------------------------- 3. a watched child is still dispatched once
# The reap loop now takes statuses with waitid(P_ALL), so it must not swallow the status of a
# service's own process: the service would then look like it was still running.
case_watched_child_still_dispatched() {
    local name=watched-still-works
    local d="$ROOT/$name"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    # A non-zero exit status: the status text then has to carry it ("terminated; exited - status
    # 3"), which is how we can tell that the reap loop dispatched this child's status to its
    # watcher rather than swallowing it while draining unrelated orphans.
    printf 'type = process\ncommand = /bin/sh -c "exit 3"\n' > "$d/svc/oneshot-exit"

    start_daemon "$d/svc" "$d/sock" "$d/log" || {
        bad "$name" "daemon did not come up" "$d/log"
        stop_daemon "$d/sock"
        return
    }

    "$NEW/dinitctl" -p "$d/sock" start oneshot-exit > /dev/null 2>&1
    local out="" i
    for i in $(seq 1 100); do
        out=$("$NEW/dinitctl" -p "$d/sock" status oneshot-exit 2>&1)
        case "$out" in
            *"State: STOPPED"*) break ;;
        esac
        sleep 0.05
    done
    stop_daemon "$d/sock"
    case "$out" in
        *"exited - status 3"*) ok "$name" ;;
        *) bad "$name" "the watched child's exit status was lost (status: $out)" "$d/log" ;;
    esac
}

case_orphan_is_reaped
case_no_zombie_accumulation
case_watched_child_still_dispatched

echo "orphan: $pass passed, $fail failed${failed_cases:+ ($failed_cases )}"
[ "$fail" = 0 ] || exit 1
exit 0
