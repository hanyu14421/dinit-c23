#!/bin/bash
# Console output tests.
#
# The "[  OK  ] svc" / "[FAILED] svc" status lines are the most visible part of dinit and
# they live outside the "does the service reach the right state" checks that the rest of
# the suite covers. They also regress silently: a wrong log level in the console gate makes
# every success line disappear while failures (ERROR) still show up, which no other test sees.
#
# Each case runs the reference build and the port side by side, normalises volatile parts
# (pids) and requires byte-identical console output.
#
#   usage: bash tests/console-tests.sh [-v]
#   env:   DINIT_REF (reference bindir), DINIT_NEW (port bindir, default build/glibc)

set -u

HERE=$(dirname "$0")
ROOT="$HERE/console-out"
REF=${DINIT_REF:-}
# These cases exist only as a comparison against the reference build, so their absence is a
# SKIP, not a pass. (The default used to be an absolute path on one machine, which turned
# "no reference here" into a wall of failures that looked like the port was broken.)
if [ -z "$REF" ]; then
    echo "[SKIP] DINIT_REF is not set: this suite compares against the reference build" >&2
    exit 77
fi
if [ ! -x "$REF/dinit" ]; then
    echo "[SKIP] DINIT_REF=$REF has no dinit binary" >&2
    exit 77
fi
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

# Wait for $1's console output to go quiet (250ms with a 5s cap). Returns 1 if
# output was still growing at the cap. Neutral between implementations: it only
# looks at each side's own output, never at an expected value.
wait_settled() {
    local log=$1 last="" stable=0 cur
    for _ in $(seq 1 100); do
        cur=$(wc -c < "$log")
        if [ "$cur" = "$last" ]; then
            stable=$((stable + 1))
            if [ "$stable" -ge 5 ]; then return 0; fi
        else
            stable=0
            last=$cur
        fi
        sleep 0.05
    done
    return 1
}

norm() {
    sed -E -e 's/\[ ?[0-9]+ ?[0-9]+ ?\]/[ PID ]/g' \
           -e 's/(Process ID|pid|PID)[ :=]*[0-9]+/\1 N/g' \
           -e 's/0x[0-9a-f]+/0xADDR/g'
}

# run_case <name> <setup-fn> [log]
#   the optional third argument "log" also passes -l <file> and compares the main log
#   channel as well, which catches status lines leaking into the log file (invisible
#   with --quiet, which is how every other suite runs).
run_case() {
    local name=$1 setup=$2 mode=${3:-}
    local dir="$ROOT/$name"
    rm -rf "$dir"
    mkdir -p "$dir/svc"
    "$setup" "$dir/svc"

    for impl in ref new; do
        local bindir sock log extra
        if [ "$impl" = ref ]; then bindir=$REF; else bindir=$NEW; fi
        sock="$dir/$impl.sock"
        log="$dir/$impl.log"
        extra=""
        if [ "$mode" = log ]; then
            extra="-l $dir/$impl.main.log"
            : > "$dir/$impl.main.log"
        fi
        : > "$log"
        setsid "$bindir/dinit" -d "$dir/svc" -p "$sock" $extra > "$log" 2>&1 < /dev/null &
        local pid=$!
        for _ in $(seq 1 60); do [ -S "$sock" ] && break; sleep 0.05; done
        [ -S "$sock" ] || { echo "  [$impl] daemon did not come up"; }
        # Wait for boot's waits-for auto-start (in depfail) to finish before issuing
        # the explicit start. Without this, the explicit start can merge into the
        # in-flight auto-start in one implementation but not the other, producing a
        # different number of [FAILED] lines purely from scheduling.
        if ! wait_settled "$log"; then
            echo "  [$impl] console output did not settle before start within 5s"
            kill -9 "$pid" 2>/dev/null
            fail=$((fail + 1))
            failed_cases="$failed_cases $name($impl-pre-did-not-settle)"
            return 1
        fi
        "$bindir/dinitctl" -p "$sock" start p1 > /dev/null 2>&1
        if ! wait_settled "$log"; then
            # Hitting the cap is not the same as having settled: something is still
            # writing after 5s, and comparing two transcripts that are still growing
            # would be comparing timing, not behaviour. Say so instead of proceeding.
            echo "  [$impl] console output did not settle within 5s"
            kill -9 "$pid" 2>/dev/null
            fail=$((fail + 1))
            failed_cases="$failed_cases $name($impl-did-not-settle)"
            return 1
        fi
        "$bindir/dinitctl" -p "$sock" shutdown > /dev/null 2>&1
        for _ in $(seq 1 40); do kill -0 "$pid" 2>/dev/null || break; sleep 0.05; done
        kill -9 "$pid" 2>/dev/null
        {
            echo "### console"
            norm < "$log"
            if [ "$mode" = log ]; then
                echo "### logfile"
                norm < "$dir/$impl.main.log"
            fi
        } > "$dir/$impl.norm"
    done

    if diff -u "$dir/ref.norm" "$dir/new.norm" > "$dir/out.diff"; then
        pass=$((pass + 1))
        echo "PASS console/$name"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases $name"
        echo "FAIL console/$name"
        [ -n "$VERBOSE" ] && sed -e 's/^/    /' "$dir/out.diff"
    fi
}

setup_ok() {
    local sd=$1
    printf 'type = internal\n' > "$sd/boot"
    printf 'type = process\ncommand = /bin/sleep 3\n' > "$sd/p1"
}

setup_fail() {
    local sd=$1
    printf 'type = internal\n' > "$sd/boot"
    printf 'type = process\ncommand = /nonexistent/definitely-not-here\n' > "$sd/p1"
}

setup_depfail() {
    local sd=$1
    printf 'type = internal\nwaits-for = p1\n' > "$sd/boot"
    printf 'type = process\ncommand = /nonexistent/definitely-not-here\n' > "$sd/p1"
}

run_case ok setup_ok
run_case fail setup_fail
run_case depfail setup_depfail
run_case logfile setup_ok log

echo "----"
echo "passed: $pass  failed: $fail"
[ -n "$failed_cases" ] && echo "failed cases:$failed_cases"
[ "$fail" -eq 0 ]