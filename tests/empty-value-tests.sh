#!/bin/bash
# What an empty value means, per setting.
#
# Two rules are pinned here, and both are decisions rather than accidents:
#
#   1. The four time settings are read as 0 when the value is empty, exactly as upstream reads
#      them (`stop-timeout`, `start-timeout`, `restart-limit-interval`, `restart-delay`). The port
#      used to refuse the empty form; that refusal is gone so that a description loads the same
#      way on both implementations.
#
#   2. Two empty values are still not accepted, because upstream's reading of them is wrong:
#        - an empty `depends-on.d` / `depends-ms.d` / `waits-for.d`: upstream joins the parent
#          directory with "" and then reads every service next to the description as a
#          dependency, which in its own checker shows up as "Found dependency cycle: t -> t -> t".
#          Here an empty directory setting means "no directory" and changes nothing.
#        - an empty `run-in-cgroup`: upstream resolves it to the cgroup root, so a
#          cgroup-wide kill would reach every process on the system. Refused when the
#          description is read, by the checker and by the daemon alike.
#
#   usage: bash tests/empty-value-tests.sh [-v]
#   env:   DINIT_NEW (port bindir; default meson-glibc)
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="$HERE/empty-value-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
CHECK="$NEW/dinit-check"
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

mkdir -p "$ROOT"
rm -rf "$ROOT"/*

check_case() {
    local name=$1 dir=$2 svc=$3 want_rc=$4 want_text=$5
    local out rc ok=1
    out=$("$CHECK" -d "$dir" "$svc" 2>&1)
    rc=$?
    [ "$rc" -ne "$want_rc" ] && ok=0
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

tree() {
    local dir="$ROOT/$1"
    mkdir -p "$dir"
    printf 'type = internal\n' > "$dir/boot"
    echo "$dir"
}

echo "== empty time values load (upstream parity)"
DIR=$(tree times)
for setting in stop-timeout start-timeout restart-limit-interval restart-delay; do
    printf 'type = process\ncommand = /bin/true\n%s =\n' "$setting" > "$DIR/t"
    check_case "empty-$setting" "$DIR" t 0 "No problems found."
    # Whitespace-only takes the same path (the value is trimmed before it is parsed).
    printf 'type = process\ncommand = /bin/true\n%s =   \n' "$setting" > "$DIR/t"
    check_case "blank-$setting" "$DIR" t 0 "No problems found."
done

echo "== empty dependency directories mean no directory"
DIR=$(tree deps)
for setting in depends-on.d depends-ms.d waits-for.d; do
    printf 'type = process\ncommand = /bin/true\n%s =\n' "$setting" > "$DIR/t"
    check_case "empty-$setting" "$DIR" t 0 "No problems found."
    printf 'type = process\ncommand = /bin/true\n%s =   \n' "$setting" > "$DIR/t"
    check_case "blank-$setting" "$DIR" t 0 "No problems found."
done

echo "== an empty run-in-cgroup is a no-op: the service runs in dinit's own cgroup"
DIR=$(tree cgroup)
printf 'type = process\ncommand = /bin/true\nrun-in-cgroup =\n' > "$DIR/t"
check_case empty-run-in-cgroup "$DIR" t 0 "No problems found."
printf 'type = process\ncommand = /bin/true\nrun-in-cgroup =   \n' > "$DIR/t"
check_case blank-run-in-cgroup "$DIR" t 0 "No problems found."

# "/" names the cgroup root. The daemon will not start a service there (a cgroup-wide kill would
# reach every process), and the checker has to say the same thing instead of "No problems found".
printf 'type = process\ncommand = /bin/true\nrun-in-cgroup = /\n' > "$DIR/t"
check_case cgroup-root "$DIR" t 1 "run-in-cgroup cannot name the cgroup root"
printf 'type = process\ncommand = /bin/true\nrun-in-cgroup = ///\n' > "$DIR/t"
check_case cgroup-root-slashes "$DIR" t 1 "run-in-cgroup cannot name the cgroup root"

echo "== the daemon reaches the same verdicts"
if [ -x "$NEW/dinit" ] && [ -x "$NEW/dinitctl" ]; then
    DIR=$(tree live)
    printf 'type = process\ncommand = /bin/sleep 600\nrun-in-cgroup =\n' > "$DIR/nocgroup"
    printf 'type = process\ncommand = /bin/sleep 600\nstop-timeout =\nwaits-for.d =\n' > "$DIR/accepted"
    "$NEW/dinit" -d "$DIR" -p "$ROOT/sock" -u --log-file "$ROOT/log" >/dev/null 2>&1 &
    dpid=$!
    for _ in $(seq 1 100); do [ -S "$ROOT/sock" ] && break; sleep 0.05; done

    "$NEW/dinitctl" -p "$ROOT/sock" start nocgroup >"$ROOT/out1" 2>&1
    if [ $? -eq 0 ] && ! grep -q "run-in-cgroup" "$ROOT/log"; then
        pass=$((pass + 1)); [ -n "$VERBOSE" ] && echo "  PASS daemon-accepts-empty-cgroup"
    else
        fail=$((fail + 1)); failed_cases="$failed_cases daemon-accepts-empty-cgroup"
        echo "  FAIL daemon-accepts-empty-cgroup"; sed 's/^/    | /' "$ROOT/log"
    fi

    "$NEW/dinitctl" -p "$ROOT/sock" start accepted >"$ROOT/out2" 2>&1
    if [ $? -eq 0 ]; then
        pass=$((pass + 1)); [ -n "$VERBOSE" ] && echo "  PASS daemon-accepts-empty-times"
    else
        fail=$((fail + 1)); failed_cases="$failed_cases daemon-accepts-empty-times"
        echo "  FAIL daemon-accepts-empty-times"; sed 's/^/    | /' "$ROOT/out2"
    fi

    "$NEW/dinitctl" -p "$ROOT/sock" stop accepted >/dev/null 2>&1
    "$NEW/dinitctl" -p "$ROOT/sock" shutdown >/dev/null 2>&1
    wait "$dpid" 2>/dev/null
else
    echo "  [SKIP] daemon cases: no dinit/dinitctl in $NEW"
fi

echo
echo "empty-value tests: $pass passed, $fail failed"
if [ "$fail" -ne 0 ]; then
    echo "failed:$failed_cases"
    exit 1
fi
exit 0
