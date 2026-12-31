#!/bin/sh
# analyzer-gate-tests.sh -- test tests/analyzer-check.sh itself.
#
# Why this exists: the gate's only job is to turn "the analyser said something the baseline
# does not accept" into a non-zero exit, and until this script existed nobody had ever fed it
# a log to see that it does. The failure mode it was blind to was the important one: a set of
# (file, category) pairs cannot see a *second* finding in a pair that is already baselined, so
# a regression landing in e.g. "dinit.c -Wanalyzer-fd-leak" reported success.
#
# The gate is driven with a fake `ninja` that prints a prepared log, so the comparison is
# exercised end to end without a real -fanalyzer pass (that takes minutes and is why the gate
# is manual). ANALYZER_CHECK_TOUCH=0 keeps the run from touching every source file.
set -u

srcdir=$(cd "$(dirname "$0")/.." && pwd)
check=$srcdir/tests/analyzer-check.sh

tmpd=$(mktemp -d "${TMPDIR:-/tmp}/analyzer-gate-tests.XXXXXX") || exit 1
trap 'rm -rf "$tmpd"' EXIT INT TERM

mkdir -p "$tmpd/bin" "$tmpd/b"
: > "$tmpd/b/build.ninja"

# The shim stands in for ninja: the gate redirects its output into <build>/analyzer.log, so
# whatever this prints is the log the comparison sees.
cat > "$tmpd/bin/ninja" <<'EOS'
#!/bin/sh
cat "$ANALYZER_GATE_LOG"
EOS
chmod +x "$tmpd/bin/ninja"

failures=0
bad() { printf 'FAIL [%s] %s\n' "$1" "$2"; failures=$((failures + 1)); }

# leak <file> <count>: printf-style log lines for one file/category pair.
pair() {
    file=$1
    category=$2
    count=$3
    i=0
    while [ "$i" -lt "$count" ]; do
        printf '/proj/src/x/%s:%d:9: warning: something [%s]\n' "$file" "$((10 + i))" "$category"
        i=$((i + 1))
    done
}

run_gate() {
    ANALYZER_GATE_LOG=$1
    ANALYZER_CHECK_TOUCH=0
    PATH=$tmpd/bin:$PATH
    export ANALYZER_GATE_LOG ANALYZER_CHECK_TOUCH PATH
    sh "$check" "$tmpd/b" > "$tmpd/out" 2>&1
    echo $?
}

# 1. Exactly what the baseline accepts, one diagnostic per pair: pass.
{ pair load-service.c -Wanalyzer-malloc-leak 1; pair dinit.c -Wanalyzer-fd-leak 1; } > "$tmpd/log1"
rc=$(run_gate "$tmpd/log1")
[ "$rc" -eq 0 ] || bad "accepts-baseline" "exit $rc: $(cat "$tmpd/out")"

# 2. A second finding in an already-baselined pair: fail, and say which pair.
{ pair load-service.c -Wanalyzer-malloc-leak 2; pair dinit.c -Wanalyzer-fd-leak 1; } > "$tmpd/log2"
rc=$(run_gate "$tmpd/log2")
[ "$rc" -eq 1 ] || bad "counted-pair" "exit $rc (a second baselined diagnostic must fail)"
grep -q 'extra: load-service.c -Wanalyzer-malloc-leak (baseline 1, now 2)' "$tmpd/out" \
    || bad "counted-pair" "did not name the pair and the counts: $(cat "$tmpd/out")"

# 3. A pair that is not in the baseline at all: fail (this is what the old gate already did).
pair other-service.c -Wanalyzer-null-dereference 1 > "$tmpd/log3"
rc=$(run_gate "$tmpd/log3")
[ "$rc" -eq 1 ] || bad "unknown-pair" "exit $rc"
grep -q 'new:   other-service.c -Wanalyzer-null-dereference' "$tmpd/out" \
    || bad "unknown-pair" "did not name the pair: $(cat "$tmpd/out")"

# 4. Fewer than the baseline accepts is a note, not a failure: a fixed diagnostic must not
#    leave the gate red (otherwise the only way to green it would be to edit the baseline,
#    which is exactly the habit the file's header warns against).
pair dinit.c -Wanalyzer-fd-leak 1 > "$tmpd/log4"
rc=$(run_gate "$tmpd/log4")
[ "$rc" -eq 0 ] || bad "absent-is-a-note" "exit $rc"
grep -q 'note:  load-service.c -Wanalyzer-malloc-leak not reported at all' "$tmpd/out" \
    || bad "absent-is-a-note" "absent baseline entry was not reported as a note"

# 5. A counted baseline line is honoured: raising the count to 2 accepts 2, still rejects 3.
#    Done by running the gate against a baseline copy the script is pointed at via a synthetic
#    source tree, which is the only way to vary the baseline without editing the repository.
mkdir -p "$tmpd/fakeroot/tests"
cp "$check" "$tmpd/fakeroot/tests/analyzer-check.sh"
cp "$srcdir/tests/analyzer-baseline.txt" "$tmpd/fakeroot/tests/analyzer-baseline.txt"
{
    printf 'load-service.c -Wanalyzer-malloc-leak 2\n'
    printf 'dinit.c -Wanalyzer-fd-leak 1\n'
} > "$tmpd/fakeroot/tests/analyzer-baseline.txt"

run_fake() {
    ANALYZER_GATE_LOG=$1
    ANALYZER_CHECK_TOUCH=0
    PATH=$tmpd/bin:$PATH
    export ANALYZER_GATE_LOG ANALYZER_CHECK_TOUCH PATH
    sh "$tmpd/fakeroot/tests/analyzer-check.sh" "$tmpd/b" > "$tmpd/out" 2>&1
    echo $?
}

rc=$(run_fake "$tmpd/log2")
[ "$rc" -eq 0 ] || bad "count-awaited" "exit $rc, a baseline count of 2 must accept 2 findings"

{ pair load-service.c -Wanalyzer-malloc-leak 3; pair dinit.c -Wanalyzer-fd-leak 1; } > "$tmpd/log5"
rc=$(run_fake "$tmpd/log5")
[ "$rc" -eq 1 ] || bad "count-awaited" "exit $rc, a baseline count of 2 must reject 3 findings"

if [ "$failures" -ne 0 ]; then
    printf '%s failures\n' "$failures"
    exit 1
fi
printf 'all analyzer gate cases passed\n'
exit 0
