#!/bin/bash
# chain-to as a real check.
#
# Upstream's dinit-check never looks at chain-to: the record it builds ignores the argument, so
# the check in finalise() is dead code and "chain-to = nosuch" is reported as "No problems
# found". The daemon then fails at run time, after the service it belongs to has already run.
# This port loads the chain target during the check, so a missing or broken target is reported
# where it can still be fixed. The behaviour is pinned here rather than only in the differential
# matrix, because the matrix records it as an expected difference from the reference and would
# happily keep recording whatever the port did.
#
#   usage: bash tests/check-chain-tests.sh [-v]
#   env:   DINIT_NEW (port bindir; default meson-glibc)
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="$HERE/check-chain-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
CHECK="$NEW/dinit-check"
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

mkdir -p "$ROOT"
rm -rf "$ROOT"/*

# check_case <name> <service dir> <service> <expected rc> <must contain>
check_case() {
    local name=$1 dir=$2 svc=$3 want_rc=$4 want_text=$5
    local out rc ok=1
    out=$("$CHECK" -d "$dir" "$svc" 2>&1)
    rc=$?
    if [ "$rc" -ne "$want_rc" ]; then ok=0; fi
    case "$out" in
        *"$want_text"*) ;;
        *) ok=0 ;;
    esac
    if [ "$ok" -eq 1 ]; then
        pass=$((pass + 1))
        [ -n "$VERBOSE" ] && echo "  PASS $name"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases $name"
        echo "  FAIL $name (rc $rc, wanted $want_rc; wanted text: $want_text)"
        echo "$out" | sed 's/^/    | /'
    fi
}

echo "== chain-to cases"

# A missing target is an error. Upstream exits 0 here.
mkdir -p "$ROOT/missing"
printf 'type = internal\n' > "$ROOT/missing/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = nosuch\n' > "$ROOT/missing/a"
check_case missing-target "$ROOT/missing" a 1 "Unable to load service 'nosuch': service description not found."

# A target that exists but does not load: the chain edge has to be walked far enough to see it.
mkdir -p "$ROOT/broken"
printf 'type = internal\n' > "$ROOT/broken/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = brokenone\n' > "$ROOT/broken/a"
printf 'type = nosuchtype\n' > "$ROOT/broken/brokenone"
check_case broken-target "$ROOT/broken" a 1 "service type must be one of:"

# A valid target is still "No problems found", and it really is loaded (the line appears).
mkdir -p "$ROOT/ok"
printf 'type = internal\n' > "$ROOT/ok/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = next\n' > "$ROOT/ok/a"
printf 'type = internal\n' > "$ROOT/ok/next"
check_case valid-target "$ROOT/ok" a 0 "Checking service: next..."

# An empty chain-to names no service at all: refused at parse time, both implementations.
mkdir -p "$ROOT/empty"
printf 'type = internal\n' > "$ROOT/empty/boot"
printf 'type = process\ncommand = /bin/true\nchain-to =\n' > "$ROOT/empty/a"
check_case empty-target "$ROOT/empty" a 1 "chain-to"

# Long chains: the walk must stay a walk. Every service has at most one chain-to successor, so
# colouring nodes as the path is built finds every cycle in one pass per node; the version that
# restarted from each service and scanned the accumulated path per step took 10.5s on the 2000-node
# case below (and 150s at 5000 nodes). The cases pin the outcome, not a time budget: a regression
# in complexity shows up as the suite taking minutes.
mkdir -p "$ROOT/longchain"
printf 'type = internal\n' > "$ROOT/longchain/boot"
n=2000
for ((i = 0; i < n; i++)); do
    if ((i + 1 < n)); then
        printf 'type = internal\nchain-to = s%d\n' $((i + 1)) > "$ROOT/longchain/s$i"
    else
        printf 'type = internal\n' > "$ROOT/longchain/s$i"
    fi
done
check_case long-chain "$ROOT/longchain" s0 0 "No problems found."

# A wide queue instead of a long chain: many services queued from one place. The queue used to
# look up a name by scanning both the loaded set and the queue itself, which made loading N
# independent services O(N^2) (5000 services took 0.49s before and 0.25s after, 20000 took 4.8s
# before and 1.0s after - both dominated by reading the files once the queue is a table). The case
# pins the outcome; a return to scanning shows up as the suite slowing down by seconds here.
mkdir -p "$ROOT/wide"
printf 'type = internal\n' > "$ROOT/wide/boot"
n=3000
wide=""
for ((i = 0; i < n; i++)); do
    printf 'type = internal\n' > "$ROOT/wide/s$i"
    wide+="waits-for = s$i"$'\n'
done
printf '%s' "$wide" >> "$ROOT/wide/boot"
check_case wide-queue "$ROOT/wide" boot 0 "No problems found."

# The same length closed into a ring: exactly one cycle is reported, not one per starting point,
# and the report names the service it comes back round to.
mkdir -p "$ROOT/longring"
printf 'type = internal\n' > "$ROOT/longring/boot"
n=2000
for ((i = 0; i < n; i++)); do
    printf 'type = internal\nchain-to = s%d\n' $(((i + 1) % n)) > "$ROOT/longring/s$i"
done
out=$("$CHECK" -d "$ROOT/longring" s0 2>&1); rc=$?
cycles=$(printf '%s\n' "$out" | grep -c "Found chain-to cycle:")
if [ $rc -eq 1 ] && [ "$cycles" -eq 1 ] && printf '%s\n' "$out" | grep -q " -> s0\."; then
    pass=$((pass + 1))
    [ -n "$VERBOSE" ] && echo "  PASS long-ring"
else
    fail=$((fail + 1))
    failed_cases="$failed_cases long-ring"
    echo "  FAIL long-ring (rc $rc, cycle blocks $cycles)"
    printf '%s\n' "$out" | tail -3 | sed 's/^/    | /'
fi

# A name that cannot be a service name is refused where it is written, with the position.
mkdir -p "$ROOT/badname"
printf 'type = internal\n' > "$ROOT/badname/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = @bad\n' > "$ROOT/badname/a"
check_case bad-name "$ROOT/badname" a 1 "invalid chain-to service name '@bad'"

# Two services chaining to each other: the walk must terminate (no recursion, no hang).
# A loop of chain-to links: each service starts the next one when it stops, so the loop never
# settles. Upstream does not see it (chain-to is not part of its check at all); this port reports
# it, with the loop spelled out.
mkdir -p "$ROOT/cycle"
printf 'type = internal\n' > "$ROOT/cycle/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = q2\n' > "$ROOT/cycle/q1"
printf 'type = process\ncommand = /bin/true\nchain-to = q1\n' > "$ROOT/cycle/q2"
check_case cycle-two "$ROOT/cycle" q1 1 "Found chain-to cycle:"
check_case cycle-two-names "$ROOT/cycle" q1 1 "q1 -> q2 -> q1."

# Three services in a ring, and a service that chains to itself.
mkdir -p "$ROOT/cycle3"
printf 'type = internal\n' > "$ROOT/cycle3/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = r2\n' > "$ROOT/cycle3/r1"
printf 'type = process\ncommand = /bin/true\nchain-to = r3\n' > "$ROOT/cycle3/r2"
printf 'type = process\ncommand = /bin/true\nchain-to = r1\n' > "$ROOT/cycle3/r3"
check_case cycle-three "$ROOT/cycle3" r1 1 "r1 -> r2 -> r3 -> r1."

mkdir -p "$ROOT/cycle-self"
printf 'type = internal\n' > "$ROOT/cycle-self/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = selfie\n' > "$ROOT/cycle-self/selfie"
check_case cycle-self "$ROOT/cycle-self" selfie 1 "selfie -> selfie."

# A chain that ends: no cycle, and nothing is reported.
mkdir -p "$ROOT/chain-ends"
printf 'type = internal\n' > "$ROOT/chain-ends/boot"
printf 'type = process\ncommand = /bin/true\nchain-to = t2\n' > "$ROOT/chain-ends/t1"
printf 'type = process\ncommand = /bin/true\n' > "$ROOT/chain-ends/t2"
check_case chain-ends "$ROOT/chain-ends" t1 0 "No problems found."

# The daemon-side counterpart: a chain target that cannot be found is logged when the service it
# belongs to finishes, instead of the chain being silently dropped.
echo "== daemon cases"
if [ -x "$NEW/dinit" ] && [ -x "$NEW/dinitctl" ]; then
    mkdir -p "$ROOT/live/svc"
    printf 'type = internal\n' > "$ROOT/live/svc/boot"
    # restart = no: a service that is restarted is not a service that stopped, and chaining only
    # happens on a clean stop that is not a restart (the same rule upstream applies).
    printf 'type = process\ncommand = /bin/sleep 0.2\nchain-to = nosuch\nrestart = no\n' \
        > "$ROOT/live/svc/chainer"
    "$NEW/dinit" -d "$ROOT/live/svc" -p "$ROOT/live/sock" -u --log-file "$ROOT/live/log" \
        >/dev/null 2>&1 &
    dpid=$!
    for _ in $(seq 1 100); do [ -S "$ROOT/live/sock" ] && break; sleep 0.05; done
    "$NEW/dinitctl" -p "$ROOT/live/sock" start chainer >"$ROOT/live/out" 2>&1
    sleep 0.8
    "$NEW/dinitctl" -p "$ROOT/live/sock" shutdown >/dev/null 2>&1
    wait "$dpid" 2>/dev/null
    if grep -q "Couldn't chain to service nosuch" "$ROOT/live/log"; then
        pass=$((pass + 1))
        [ -n "$VERBOSE" ] && echo "  PASS daemon-logs-missing-chain"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases daemon-logs-missing-chain"
        echo "  FAIL daemon-logs-missing-chain"
        sed 's/^/    | /' "$ROOT/live/log"
    fi

    # And the positive half: a target that does exist is actually started when the service stops.
    printf 'type = internal\n' > "$ROOT/live/svc/next"
    printf 'type = process\ncommand = /bin/sleep 0.2\nchain-to = next\nrestart = no\n' \
        > "$ROOT/live/svc/chainer2"
    rm -f "$ROOT/live/log"
    "$NEW/dinit" -d "$ROOT/live/svc" -p "$ROOT/live/sock" -u --log-file "$ROOT/live/log" \
        >/dev/null 2>&1 &
    dpid=$!
    for _ in $(seq 1 100); do [ -S "$ROOT/live/sock" ] && break; sleep 0.05; done
    "$NEW/dinitctl" -p "$ROOT/live/sock" start chainer2 >"$ROOT/live/out2" 2>&1
    sleep 0.8
    "$NEW/dinitctl" -p "$ROOT/live/sock" shutdown >/dev/null 2>&1
    wait "$dpid" 2>/dev/null
    if grep -q "service next started" "$ROOT/live/log"; then
        pass=$((pass + 1))
        [ -n "$VERBOSE" ] && echo "  PASS daemon-starts-chain-target"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases daemon-starts-chain-target"
        echo "  FAIL daemon-starts-chain-target"
        sed 's/^/    | /' "$ROOT/live/log"
    fi

else
    echo "  [SKIP] daemon cases: no dinit/dinitctl in $NEW"
fi

echo
echo "chain tests: $pass passed, $fail failed"
if [ "$fail" -ne 0 ]; then
    echo "failed:$failed_cases"
    exit 1
fi
exit 0
