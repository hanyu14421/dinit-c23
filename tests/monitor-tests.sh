#!/bin/bash
# dinit-monitor differential tests.
#
# dinit-monitor has no visible state of its own: its whole contract is (a) the CLI -- argument
# parsing, help text, error messages, exit status -- and (b) the sequence of notification
# commands it executes in response to control-socket events. Neither is covered by the other
# suites, and the port originally shipped a completely different option set (-s <list>,
# -p/--print, -1/--one-shot, $DINIT_SVNAME style substitution), so every case here compares
# the reference and the port running side by side against their own daemon.
#
#   usage: bash tests/monitor-tests.sh [-v]
#   env:   DINIT_REF (reference bindir), DINIT_NEW (port bindir, default build/glibc)

set -u

HERE=$(dirname "$0")
ROOT="$HERE/monitor-out"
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

mkdir -p "$ROOT"

# ---------------------------------------------------------------- CLI only (no daemon needed)

# The version line is compared by shape, not by number: the reference build's version comes from
# whichever upstream snapshot it was built from (a dev tree reports e.g. "0.23.1pre"), and the port
# reports its own release version. What matters here is that dinit-monitor prints the same line
# format, which every other character of the comparison still enforces.
norm_version() {
    sed -E 's/^(Dinit version )[^ ]+(\.[[:space:]]*)$/\1<version>\2/' "$1"
}

run_cli_case() {
    local name=$1
    shift
    local rc_ref rc_new
    "$REF/dinit-monitor" "$@" >"$ROOT/cli-$name.ref.raw" 2>"$ROOT/cli-$name.ref.err"; rc_ref=$?
    "$NEW/dinit-monitor" "$@" >"$ROOT/cli-$name.new.raw" 2>"$ROOT/cli-$name.new.err"; rc_new=$?
    norm_version "$ROOT/cli-$name.ref.raw" >"$ROOT/cli-$name.ref.out"
    norm_version "$ROOT/cli-$name.new.raw" >"$ROOT/cli-$name.new.out"

    local ok=1
    [ "$rc_ref" -eq "$rc_new" ] || ok=0
    diff -q "$ROOT/cli-$name.ref.out" "$ROOT/cli-$name.new.out" >/dev/null || ok=0
    diff -q "$ROOT/cli-$name.ref.err" "$ROOT/cli-$name.new.err" >/dev/null || ok=0

    if [ $ok -eq 1 ]; then
        pass=$((pass + 1))
        [ -n "$VERBOSE" ] && echo "  PASS cli/$name"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases cli/$name"
        echo "  FAIL cli/$name (rc $rc_ref/$rc_new)"
        diff "$ROOT/cli-$name.ref.out" "$ROOT/cli-$name.new.out" | head -12
        diff "$ROOT/cli-$name.ref.err" "$ROOT/cli-$name.new.err" | head -12
    fi
}

# ------------------------------------------------------------------------------ runtime cases

setup_services() {
    local sd=$1
    printf 'type = internal\n' > "$sd/boot"
    printf 'type = process\ncommand = /bin/sleep 100\n' > "$sd/svc1"
    printf 'type = process\ncommand = /nonexistent/definitely-not-here\n' > "$sd/failsvc"
}

start_daemon() {
    local bindir=$1 dir=$2
    setsid "$bindir/dinit" -d "$dir/svc" -p "$dir/sock" > "$dir/dinit.log" 2>&1 < /dev/null &
    for _ in $(seq 1 80); do [ -S "$dir/sock" ] && return 0; sleep 0.05; done
    echo "  [daemon did not come up: $dir]" >&2
    return 1
}

# run_body <case> <bindir> <dir>
run_body() {
    local name=$1 bindir=$2 dir=$3
    local mon=$bindir/dinit-monitor ctl=$bindir/dinitctl ev=$dir/events

    : > "$ev"

    case $name in
    basic)
        "$mon" -u -p "$dir/sock" -c "sh -c \"echo %n:%s >> $ev\"" svc1 > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.3
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.5
        "$ctl" -p "$dir/sock" stop svc1 >/dev/null 2>&1; sleep 0.5
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    failed)
        "$mon" -u -p "$dir/sock" -c "sh -c \"echo %n:%s >> $ev\"" failsvc > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.3
        "$ctl" -p "$dir/sock" start failsvc >/dev/null 2>&1; sleep 0.6
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    initial)
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.4
        "$mon" -u -i -p "$dir/sock" -c "sh -c \"echo %n:%s >> $ev\"" svc1 failsvc > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.6
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    exit_after)
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.4
        "$mon" -u -i -e -p "$dir/sock" -c "sh -c \"echo %n:%s >> $ev\"" svc1 failsvc > "$dir/mon.out" 2>&1
        echo "rc=$?" >> "$dir/mon.out"
        ;;
    strings)
        "$mon" -u -p "$dir/sock" --str-started up --str-stopped down --str-failed oops \
            -c "sh -c \"echo %n:%s >> $ev\"" svc1 failsvc > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.3
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.4
        "$ctl" -p "$dir/sock" stop svc1 >/dev/null 2>&1; sleep 0.4
        "$ctl" -p "$dir/sock" start failsvc >/dev/null 2>&1; sleep 0.6
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    subst)
        # %n/%s/%v substitution plus quote handling: a quoted argument keeps its space and the
        # quote characters themselves are dropped before exec.
        # NOTE: unknown specifiers (%x) and a trailing lone '%' are *not* compared. Upstream's
        # else-branch appends cmd_part_str[i] where it means cmd_part.str[i]; and the trailing-%
        # path still runs through that same arm for the following ']'. Both are out-of-bounds
        # reads whose results vary with the surrounding heap, so there is no stable behaviour
        # to match, and the port keeps the documented one ("output as is").
        "$mon" -u -p "$dir/sock" -c "sh -c \"echo [%n][%s][%v][quoted arg] >> $ev\"" svc1 > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.3
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.5
        "$ctl" -p "$dir/sock" stop svc1 >/dev/null 2>&1; sleep 0.5
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    whitespace)
        # Newline and carriage return outside quotes separate arguments just like space/tab
        # (upstream splits with std::isspace in the classic locale), while spaces inside quotes
        # are still preserved.
        "$mon" -u -p "$dir/sock" -c "$(printf 'sh\r\n-c\t"echo [%%n:%%s][two words] >> %s"')" svc1 > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.3
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.5
        "$ctl" -p "$dir/sock" stop svc1 >/dev/null 2>&1; sleep 0.5
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    env)
        "$mon" -u -E -i -p "$dir/sock" -c "sh -c \"echo %n=%v:%s >> $ev\"" FOO > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.4
        "$ctl" -p "$dir/sock" setenv FOO=bar >/dev/null 2>&1; sleep 0.5
        "$ctl" -p "$dir/sock" unsetenv FOO >/dev/null 2>&1; sleep 0.5
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    env_long)
        # A value longer than 251 bytes. The event's payload is sized by the length field inside
        # its fixed part, so nothing in the protocol caps it at 255 bytes; a daemon that trims it
        # to fit drops the terminating NUL, and the monitor then reports "malformed environment
        # data" and exits instead of reporting the change.
        "$mon" -u -E -i -p "$dir/sock" -c "sh -c \"echo %n:%s >> $ev\"" LONGVAR > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.4
        local val
        val=$(printf 'x%.0s' $(seq 1 400))
        "$ctl" -p "$dir/sock" setenv "LONGVAR=$val" >/dev/null 2>&1; sleep 0.5
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    cmd_fail)
        # Notification command exits non-zero / is killed by a signal: message text must match.
        "$mon" -u -p "$dir/sock" -c "false" svc1 > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.3
        "$ctl" -p "$dir/sock" start svc1 >/dev/null 2>&1; sleep 0.5
        kill $m 2>/dev/null; wait $m 2>/dev/null
        ;;
    conn_closed)
        "$mon" -u -p "$dir/sock" -c "true" svc1 > "$dir/mon.out" 2>&1 &
        local m=$!; sleep 0.4
        kill -TERM $(pgrep -f "dinit -d $dir/svc" | head -1) 2>/dev/null; sleep 0.8
        wait $m 2>/dev/null
        echo "rc=$?" >> "$dir/mon.out"
        ;;
    esac
}

run_case() {
    local name=$1
    local dir="$ROOT/$name"
    rm -rf "$dir"
    mkdir -p "$dir/svc.tmpl"
    setup_services "$dir/svc.tmpl"
    local ok=1

    for impl in ref new; do
        local bindir d="$dir/$impl"
        if [ "$impl" = ref ]; then bindir=$REF; else bindir=$NEW; fi
        mkdir -p "$d"
        cp -r "$dir/svc.tmpl" "$d/svc"
        start_daemon "$bindir" "$d" || ok=0
        ( run_body "$name" "$bindir" "$d" )
        pkill -f "dinit -d $d/svc" 2>/dev/null
        sleep 0.1
        : > "$d/dinit.log"
    done

    for f in events mon.out; do
        if ! diff -q "$dir/ref/$f" "$dir/new/$f" >/dev/null 2>&1; then
            ok=0
        fi
    done

    if [ $ok -eq 1 ]; then
        pass=$((pass + 1))
        [ -n "$VERBOSE" ] && echo "  PASS $name"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases $name"
        echo "  FAIL $name"
        diff "$dir/ref/events" "$dir/new/events" | head -12
        diff "$dir/ref/mon.out" "$dir/new/mon.out" | head -12
    fi
}

# --------------------------------------------------------------------------------------- main

printf '== monitor CLI ==\n'
run_cli_case help
run_cli_case noargs
run_cli_case version --version
run_cli_case noservice foo
run_cli_case nocmd -c true
run_cli_case onecmd foo -c
run_cli_case onecmd2 foo --command
run_cli_case nopath foo -c true -p
run_cli_case strarg foo -c true --str-set
run_cli_case strarg2 foo -c true --str-started
run_cli_case badsocket foo -c true -p /nonexistent/sock

printf '== monitor runtime ==\n'
for c in basic failed initial exit_after strings subst whitespace env env_long cmd_fail conn_closed; do
    run_case "$c"
done

echo "----"
echo "passed: $pass  failed: $fail"
[ -n "$failed_cases" ] && echo "failed cases:$failed_cases"
[ "$fail" -eq 0 ]