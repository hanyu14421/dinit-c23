#!/bin/bash
# A parameterised instance keeps a placeholder named after the *full* name ('worker@blue').
# Loading the instance again has to adopt that placeholder. Looking the placeholder up by the
# bare base name found nothing, so the instance was created as a second record with the same
# name while the placeholder stayed behind, still holding the ordering links that other
# services reference -- visible in 'dinitctl list' as two 'worker@blue' entries.
#
# The check is deliberately on the listing, not on internals: after the instance is stopped
# and unloaded and its referrer reloaded, starting it again must leave exactly one record.

set -u

BIN=${DINIT_NEW:-}
if [[ -z $BIN ]]; then
    echo "DINIT_NEW must point at the build directory" >&2
    exit 2
fi
DINIT=$BIN/dinit
DINITCTL=$BIN/dinitctl

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
SD=$WORK/sd
mkdir -p "$SD"

cat > "$SD/boot" <<'EOF'
type = internal
depends-on = order
EOF
cat > "$SD/order" <<'EOF'
type = internal
before = worker@blue
EOF
cat > "$SD/worker" <<'EOF'
type = process
command = /bin/sleep 600
EOF

SOCK=$WORK/sock
FAILED=0
fail() { echo "FAIL param-absorb/$1"; FAILED=$((FAILED + 1)); }
pass() { echo "PASS param-absorb/$1"; }

"$DINIT" -u -d "$SD" -p "$SOCK" > "$WORK/daemon.log" 2>&1 &
DPID=$!
for _ in $(seq 100); do [[ -S $SOCK ]] && break; sleep 0.1; done
if [[ ! -S $SOCK ]]; then
    echo "daemon did not start:"; cat "$WORK/daemon.log"; exit 1
fi
ctl() { "$DINITCTL" -u -p "$SOCK" "$@" 2>&1; }

count_records() { ctl list | grep -c "worker@blue"; }

ctl start worker@blue > /dev/null || fail "instance does not start the first time"
ctl stop worker@blue > /dev/null
ctl unload worker@blue > /dev/null
ctl reload order > /dev/null || fail "referrer does not reload"

# 'order' still says 'before = worker@blue', but reloading it must not load that target again:
# the name becomes a placeholder, and 'list' skips placeholders (as upstream does). The link
# survives, which the next check shows - starting the instance has to absorb the placeholder.
if [[ $(count_records) -eq 0 ]]; then pass "reload does not load the ordering target"; else
    fail "reload does not load the ordering target (got $(count_records) records)"; fi

ctl start worker@blue > /dev/null || fail "instance does not start again"
n=$(count_records)
if [[ $n -eq 1 ]]; then pass "absorbed, one record only"; else
    fail "absorbed, one record only (got $n records)"; fi

# The same again without the reload in between: the record that absorbed the placeholder must
# itself still be the target of 'order's link, so unloading it recreates the placeholder.
ctl stop worker@blue > /dev/null
ctl unload worker@blue > /dev/null
ctl reload order > /dev/null
ctl start worker@blue > /dev/null || fail "instance does not restart after absorbing"
n=$(count_records)
if [[ $n -eq 1 ]]; then pass "stays absorbed across a second cycle"; else
    fail "stays absorbed across a second cycle (got $n records)"; fi

ctl stop worker@blue > /dev/null 2>&1
kill "$DPID" 2> /dev/null
wait "$DPID" 2> /dev/null

if [[ $FAILED -ne 0 ]]; then
    echo "param-absorb: $FAILED failed"
    exit 1
fi
echo "param-absorb: all passed"
