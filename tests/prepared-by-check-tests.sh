#!/bin/bash
# dinit-check lint for 'prepared-by' vs 'smooth-recovery'.
#
# 'prepared-by' asks for the preparation service to be re-run whenever the dependent service is
# restarted. 'smooth-recovery' restarts the process in place, without ever taking the service
# through the stopped state, so the dependent is never "restarted" from the preparation
# service's point of view and the preparation step is silently skipped.
#
# Upstream documents the interaction but accepts the combination without a word. Refusing it
# would reject configurations that work as documented, so this port prints a warning instead:
# the daemon still loads the service, dinit-check still exits 0, the operator is just told that
# the two settings do not do what they look like they do together.
#
#   usage: bash tests/prepared-by-check-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default meson-glibc), DINIT_REF (reference bindir, optional)

set -u

HERE=$(dirname "$0")
ROOT="$(cd "$HERE" && pwd)/prepared-by-check-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
REF=${DINIT_REF:-}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS prepared-by-check/$1"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL prepared-by-check/$1: $2"
    [ -n "${3:-}" ] && [ -n "$VERBOSE" ] && sed -e 's/^/    /' "$3"
}

dir_for() {
    local d="$ROOT/$1"
    rm -rf "$d"
    mkdir -p "$d"
    printf '%s\n' "$d"
}

# check <bindir> <dir> <service> <outfile>
check() {
    "$1/dinit-check" -d "$2" "$3" >"$4" 2>&1
    return $?
}

mkdir -p "$ROOT"

# 1. Both settings: a warning, and the checker still exits 0 (this is advice, not a rejection).
d=$(dir_for both)
cat >"$d/svc" <<'EOS'
type = process
command = /bin/cat
prepared-by = prep
smooth-recovery = yes
EOS
cat >"$d/prep" <<'EOS'
type = scripted
command = /bin/true
EOS
check "$NEW" "$d" svc "$ROOT/both.new"
rc=$?
if [ $rc -ne 0 ]; then
    bad both "dinit-check exited $rc, expected 0"
elif ! grep -q "smooth-recovery.*prepared by 'prep'" "$ROOT/both.new"; then
    bad both "warning not printed" "$ROOT/both.new"
elif ! grep -q "No problems found" "$ROOT/both.new"; then
    bad both "warning was counted as a problem" "$ROOT/both.new"
else
    ok both
fi

# 1b. The reference checker is silent about the same tree: this warning is a deliberate
#     addition, not inherited behaviour. (Optional: skipped when no reference build.)
if [ -n "$REF" ] && [ -x "$REF/dinit-check" ]; then
    check "$REF" "$d" svc "$ROOT/both.ref"
    if grep -q "smooth-recovery" "$ROOT/both.ref"; then
        bad both_ref_silent "the reference checker already warns; this is not a deviation"
    else
        ok both_ref_silent
    fi
fi

# 2. 'prepared-by' alone is the documented, working combination: no warning.
d=$(dir_for prepared_only)
cat >"$d/svc" <<'EOS'
type = process
command = /bin/cat
prepared-by = prep
EOS
cp "$ROOT/both/prep" "$d/prep"
check "$NEW" "$d" svc "$ROOT/prepared_only.new"
if grep -q "smooth-recovery" "$ROOT/prepared_only.new"; then
    bad prepared_only "warning printed without smooth-recovery" "$ROOT/prepared_only.new"
else
    ok prepared_only
fi

# 3. 'smooth-recovery' alone (no preparation service): no warning.
d=$(dir_for smooth_only)
cat >"$d/svc" <<'EOS'
type = process
command = /bin/cat
smooth-recovery = yes
EOS
check "$NEW" "$d" svc "$ROOT/smooth_only.new"
if grep -q "smooth-recovery.*prepared by" "$ROOT/smooth_only.new"; then
    bad smooth_only "warning printed without prepared-by" "$ROOT/smooth_only.new"
else
    ok smooth_only
fi

# 4. The daemon itself must still load and start such a service pair: the warning lives in the
#    checker only, so a configuration that was accepted before keeps working.
d=$(dir_for daemon_accepts)
cat >"$d/boot" <<'EOS'
type = internal
depends-on = svc
EOS
cat >"$d/prep" <<'EOS'
type = scripted
command = /bin/true
EOS
cat >"$d/svc" <<'EOS'
type = process
command = /bin/sleep 30
prepared-by = prep
smooth-recovery = yes
EOS
sock=$(mktemp -u /tmp/prepared-by-sock.XXXXXX)
{ timeout -s KILL 5 "$NEW/dinit" -d "$d" -p "$sock" boot >"$ROOT/daemon_accepts.new" 2>&1; } 2>/dev/null
rm -f "$sock"
if grep -qi "error" "$ROOT/daemon_accepts.new"; then
    bad daemon_accepts "daemon reported an error" "$ROOT/daemon_accepts.new"
else
    ok daemon_accepts
fi

echo ""
echo "prepared-by-check: $pass passed, $fail failed"
[ -n "$failed_cases" ] && echo "failed:$failed_cases"
[ $fail -eq 0 ]
