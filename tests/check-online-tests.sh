#!/bin/bash
# dinit-check differential tests (offline + --online).
#
# dinit-check walks service descriptions and prints diagnostics; its contract is the text it
# writes plus its exit status. The port originally had `-p` / `--online` as no-ops and resolved
# variables against the wrong environment, so every case here runs the reference checker and the
# port side by side and compares byte for byte.
#
# Two classes of cases:
#   cli/*    - no daemon needed (option parsing, socket errors, offline substitution warnings).
#   online/* - a real daemon per implementation; the checker has to fetch the service
#              directories and the remote environment over the control protocol.
#
#   usage: bash tests/check-online-tests.sh [-v]
#   env:   DINIT_REF (reference bindir), DINIT_NEW (port bindir, default meson-glibc)

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="$HERE/check-out"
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
daemons=""

mkdir -p "$ROOT"
rm -rf "$ROOT"/*

cleanup() {
    for p in $daemons; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

report() {
    local name=$1 ok=$2 rc_ref=$3 rc_new=$4 side=$5
    if [ "$ok" -eq 1 ]; then
        pass=$((pass + 1))
        [ -n "$VERBOSE" ] && echo "  PASS $name"
    else
        fail=$((fail + 1))
        failed_cases="$failed_cases $name"
        echo "  FAIL $name (rc $rc_ref/$rc_new)"
        [ -n "$side" ] && diff "$side.ref.out" "$side.new.out" | head -12
        [ -n "$side" ] && diff "$side.ref.err" "$side.new.err" | head -12
    fi
}

# ---------------------------------------------------------------------------- service trees

# checkdir_tree <dir>: the tree both checkers are run against.
#   boot     (internal, pulls in a)     a        (long-running)
#   probe    depends on $DEPNAME -> exercises variable substitution
#   hasvar   depends on $REMOTE_ONLY   -> defined in the daemon env only
setup_tree() {
    local sd=$1
    mkdir -p "$sd"
    printf 'type = internal\nwaits-for = a\n' > "$sd/boot"
    printf 'type = process\ncommand = /bin/sleep 300\n' > "$sd/a"
    printf 'type = process\ndepends-on = $DEPNAME\ncommand = /bin/true\n' > "$sd/probe"
    printf 'type = process\ndepends-on = $REMOTE_ONLY\ncommand = /bin/true\n' > "$sd/hasvar"
    printf 'type = process\ncommand = $DIRVAR/bin/true\n' > "$sd/cmdvar"
    # #100: a variable the description itself adds (here from 'export-service-name') has to be
    # visible to the values substituted for the file-path settings. The logfile check prints the
    # substituted directory, so both implementations must print the same path - 'd100-expname'
    # here, 'd100-' if the substitution silently falls back to the daemon environment alone.
    printf 'type = process\ncommand = /bin/true\nload-options = export-service-name\nlog-type = file\nlogfile = /nonexistent/d100-$DINIT_SERVICE/x.log\n' > "$sd/expname"
}

# ---------------------------------------------------------------- CLI cases (no daemon)

run_cli_case() {
    local name=$1
    shift
    local base="$ROOT/cli-$name"
    local rc_ref rc_new ok=1

    env -u DEPNAME -u DIRVAR -u REMOTE_ONLY "$REF/dinit-check" "$@" >"$base.ref.out" 2>"$base.ref.err"
    rc_ref=$?
    env -u DEPNAME -u DIRVAR -u REMOTE_ONLY "$NEW/dinit-check" "$@" >"$base.new.out" 2>"$base.new.err"
    rc_new=$?

    [ "$rc_ref" -eq "$rc_new" ] || ok=0
    cmp -s "$base.ref.out" "$base.new.out" || ok=0
    cmp -s "$base.ref.err" "$base.new.err" || ok=0
    report "cli/$name" $ok "$rc_ref" "$rc_new" "$base"
}

# run_cli_with_env <case> <VAR=value> -- <args...>
run_cli_with_env() {
    local name=$1 assign=$2
    shift 2
    [ "$1" = "--" ] && shift
    local base="$ROOT/cli-$name"
    local rc_ref rc_new ok=1

    env -u DEPNAME -u REMOTE_ONLY -u caf "$assign" "$REF/dinit-check" "$@" >"$base.ref.out" 2>"$base.ref.err"
    rc_ref=$?
    env -u DEPNAME -u REMOTE_ONLY -u caf "$assign" "$NEW/dinit-check" "$@" >"$base.new.out" 2>"$base.new.err"
    rc_new=$?

    [ "$rc_ref" -eq "$rc_new" ] || ok=0
    cmp -s "$base.ref.out" "$base.new.out" || ok=0
    cmp -s "$base.ref.err" "$base.new.err" || ok=0
    report "cli/$name" $ok "$rc_ref" "$rc_new" "$base"
}

# --------------------------------------------------------------------- daemon-backed cases

start_daemon() {
    local bindir=$1 dir=$2
    local envs=()
    [ "$3" = "noenv" ] && envs=(env -u DEPNAME -u DIRVAR -u REMOTE_ONLY)
    mkdir -p "$dir"
    setup_tree "$dir/svc"
    # The daemon must have a variable the checker does not have, to prove the remote environment
    # is really used.
    setsid "${envs[@]}" "$bindir/dinit" -d "$dir/svc" -p "$dir/sock" -u --quiet --container \
        >"$dir/dinit.log" 2>&1 </dev/null &
    local pid=$!
    daemons="$daemons $pid"
    for _ in $(seq 1 100); do
        [ -S "$dir/sock" ] && return 0
        sleep 0.05
    done
    echo "  [daemon did not come up: $bindir]" >&2
    cat "$dir/dinit.log" >&2
    return 1
}

# start_daemon_with_env <bindir> <dir> <VAR=value>...
start_daemon_with_env() {
    local bindir=$1 dir=$2
    shift 2
    local envs=(env -u DEPNAME -u DIRVAR -u REMOTE_ONLY)
    for v in "$@"; do envs+=("$v"); done
    mkdir -p "$dir"
    setup_tree "$dir/svc"
    setsid "${envs[@]}" "$bindir/dinit" -d "$dir/svc" -p "$dir/sock" -u --quiet --container \
        >"$dir/dinit.log" 2>&1 </dev/null &
    local pid=$!
    daemons="$daemons $pid"
    for _ in $(seq 1 100); do
        [ -S "$dir/sock" ] && return 0
        sleep 0.05
    done
    echo "  [daemon did not come up: $bindir]" >&2
    cat "$dir/dinit.log" >&2
    return 1
}

# run_online_case <case> <checker> <sock> <dir> [extra env...] -- <args...>
run_online_case() {
    local name=$1 checker=$2 sock=$3 dir=$4
    shift 4
    local envs=()
    while [ "$1" != "--" ]; do envs+=("$1"); shift; done
    shift
    local base="$ROOT/online-$name"
    local rc_ref rc_new ok=1

    env -u DEPNAME -u DIRVAR -u REMOTE_ONLY "${envs[@]}" "$REF/dinit-check" -n -p "$sock" "$@" \
        >"$base.ref.out" 2>"$base.ref.err"; rc_ref=$?
    env -u DEPNAME -u DIRVAR -u REMOTE_ONLY "${envs[@]}" "$NEW/dinit-check" -n -p "$sock" "$@" \
        >"$base.new.out" 2>"$base.new.err"; rc_new=$?

    [ "$rc_ref" -eq "$rc_new" ] || ok=0
    cmp -s "$base.ref.out" "$base.new.out" || ok=0
    cmp -s "$base.ref.err" "$base.new.err" || ok=0
    report "online/$name" $ok "$rc_ref" "$rc_new" "$base"
}

# --------------------------------------------------------------------------------------- main

echo "== CLI cases"
run_cli_case help --help
run_cli_case bad-socket -n -p "$ROOT/definitely-not-here.sock"
run_cli_case no-socket-arg -p
run_cli_case unknown-opt --bogus
run_cli_case env-file-missing -d "$ROOT/nodir" --env-file "$ROOT/missing.env"
run_cli_case env-file-only --env-file "$ROOT/missing.env" -d "$ROOT/nodir"

# Offline variable substitution: the checker has to warn once, then substitute from the real
# environment (plus any env file).
mkdir -p "$ROOT/tree"
setup_tree "$ROOT/tree"
run_cli_with_env var-warn DEPNAME=a -- -d "$ROOT/tree" probe
run_cli_with_env var-warn-cmd DIRVAR=/usr -- -d "$ROOT/tree" cmdvar
run_cli_with_env invalid-dep DEPNAME=.bogus -- -d "$ROOT/tree" probe
run_cli_case no-var-warn -d "$ROOT/tree" boot
run_cli_case svc-name-in-path -d "$ROOT/tree" expname

# A UTF-8 environment variable name (#178). Upstream takes name characters from the classic locale
# ctype facet, where bytes >= 0x80 belong to no class and therefore pass; a name read with
# isalpha()/isalnum() stops at the first non-ASCII byte, so "$caf\xc3\xa9" silently expanded the
# variable "caf" and kept "\xc3\xa9" as literal text. 'caf' is unset here and 'caf\xc3\xa9' points at
# the executable, so the broken parse is visible as a bad executable path.
mkdir -p "$ROOT/envname-utf8"
printf 'type = internal\nwaits-for = x\n' > "$ROOT/envname-utf8/boot"
printf 'type = process\ncommand = $caf\xc3\xa9\n' > "$ROOT/envname-utf8/x"
utf8_assign=$(printf 'caf\xc3\xa9=/bin/echo')
run_cli_with_env envname-utf8 "$utf8_assign" -- -d "$ROOT/envname-utf8" boot

# Same name in the braced form, with the default-value syntax that follows it.
mkdir -p "$ROOT/envname-utf8-braced"
printf 'type = internal\nwaits-for = x\n' > "$ROOT/envname-utf8-braced/boot"
printf 'type = process\ncommand = ${caf\xc3\xa9-/bin/echo}\n' > "$ROOT/envname-utf8-braced/x"
run_cli_case envname-utf8-braced -d "$ROOT/envname-utf8-braced" boot

# A long argument list (#179): part positions are appended with a tail pointer, so one setting
# with N parts costs O(N). The per-append tail search that preceded it made this quadratic -
# 20000 arguments took 243 ms instead of 4 ms, all of it inside the parser.
mkdir -p "$ROOT/long-args"
printf 'type = internal\nwaits-for = x\ncommand = /bin/true\n' > "$ROOT/long-args/boot"
{ printf 'type = process\ncommand = /bin/echo'; for _ in $(seq 1 20000); do printf ' a'; done; printf '\n'; } > "$ROOT/long-args/x"
run_cli_case long-arg-list -d "$ROOT/long-args" boot

# 'command += ...' keeps an existing empty argument (#180): after 'command = ""' the empty
# string is still argument 0, so the checker warns about an empty executable. The port used the
# length of the accumulated command to decide between append and replace, dropped the argument and
# made /bin/echo the executable - no warning at all.
mkdir -p "$ROOT/plus-empty"
printf 'type = internal\nwaits-for = x\ncommand = /bin/true\n' > "$ROOT/plus-empty/boot"
printf 'type = process\ncommand = ""\ncommand += /bin/echo hello\n' > "$ROOT/plus-empty/x"
run_cli_case plus-assign-empty-part -d "$ROOT/plus-empty" boot

# Malformed line continuations (#181): upstream throws out of the line parser, so nothing that
# follows is parsed and the failure is a service-level one ("Unable to load service '<svc>': ..."
# from the checker). Reporting the problem and then parsing the truncated prefix made
# 'command = /bin/echo hi \' at EOF load as the command '/bin/echo hi', i.e. an invalid
# description silently became a runnable one.
mkdir -p "$ROOT/cont-eof"
printf 'type = internal\nwaits-for = x\ncommand = /bin/true\n' > "$ROOT/cont-eof/boot"
printf 'type = process\ncommand = /bin/echo hi \\' > "$ROOT/cont-eof/x"
run_cli_case continuation-eof -d "$ROOT/cont-eof" boot

mkdir -p "$ROOT/cont-noindent"
printf 'type = internal\nwaits-for = x\ncommand = /bin/true\n' > "$ROOT/cont-noindent/boot"
printf 'type = process\ncommand = /bin/echo hi \\\nnot-indented\n' > "$ROOT/cont-noindent/x"
run_cli_case continuation-no-indent -d "$ROOT/cont-noindent" boot

# The valid form must keep working: an indented continuation line is still one setting.
mkdir -p "$ROOT/cont-ok"
printf 'type = internal\nwaits-for = x\ncommand = /bin/true\n' > "$ROOT/cont-ok/boot"
printf 'type = process\ncommand = /bin/echo hi \\\n   there\n' > "$ROOT/cont-ok/x"
run_cli_case continuation-ok -d "$ROOT/cont-ok" boot

# Syntax cases: a small tree that exercises the assignment-operator matrix (which settings
# accept '+=' / ':' at all) and the rlimit-* names.
mkdir -p "$ROOT/syntax"
printf 'type = process\ncommand += /x\nstop-command += /y\ndepends-on += x\noptions += runs-on-console\nnice += 5\nlog-type += buffer\ndepends-on = x\n' > "$ROOT/syntax/boot"
printf 'type = internal\n' > "$ROOT/syntax/x"
run_cli_case plus-assign -d "$ROOT/syntax"

mkdir -p "$ROOT/rlimit"
printf 'type = process\ncommand = /bin/true\nrlimit-addrspace = 100M\nrlimit-bogus = 1\nrlimit-stack = 2\nrlimit-nofile = 100\nrlimit-core = 0\nrlimit-data = 200000000\n' > "$ROOT/rlimit/boot"
run_cli_case rlimit-names -d "$ROOT/rlimit"

# Values that must be refused. Every one of these used to be either accepted silently or
# fatal: an unknown `type` fell through to a default lifetime model, an unknown `log-type`
# left `log_type` untouched, and an empty value (`type =`, `depends-on =`) handed a NULL to
# the first strcmp/strdup, taking the loader down with it -- in PID 1, that is init dying on
# a malformed service file. Caught by comparing malformed input against the reference, which
# these cases now pin.
mkdir -p "$ROOT/validation"
printf 'type = bogus\ncommand = /bin/true\n' > "$ROOT/validation/badtype"
printf 'type =\ncommand = /bin/true\n' > "$ROOT/validation/emptytype"
printf 'type = process\ncommand = /bin/true\nlog-type = bogus\n' > "$ROOT/validation/badlogtype"
printf 'type = process\ncommand = /bin/true\ndepends-on =\n' > "$ROOT/validation/emptydep"
printf 'type = process\ncommand = /bin/true\nstop-timeout = abc\n' > "$ROOT/validation/badtmo"
printf 'type = process\ncommand = /bin/true\nstop-timeout = 1,5\n' > "$ROOT/validation/commatmo"
run_cli_case bad-service-type -d "$ROOT/validation" badtype
run_cli_case empty-service-type -d "$ROOT/validation" emptytype
run_cli_case bad-log-type -d "$ROOT/validation" badlogtype
run_cli_case empty-dep-name -d "$ROOT/validation" emptydep
run_cli_case bad-stop-timeout -d "$ROOT/validation" badtmo
run_cli_case comma-stop-timeout -d "$ROOT/validation" commatmo

# env file: one variable from the file is used for substitution, offline only.
printf 'ENVFILE_VAR=/tmp\n' > "$ROOT/tree/check.env"
printf 'type = process\ncommand = $ENVFILE_VAR/bin/true\n' > "$ROOT/tree/cmdenv"
run_cli_case env-file-use -d "$ROOT/tree" --env-file "$ROOT/tree/check.env" cmdenv

echo "== online cases"
if start_daemon_with_env "$REF" "$ROOT/ref" REMOTE_ONLY=a; then
    if start_daemon_with_env "$NEW" "$ROOT/new" REMOTE_ONLY=a; then
        RSOCK="$ROOT/ref/sock"
        NSOCK="$ROOT/new/sock"
        RSVC="$ROOT/ref/svc"
        NSVC="$ROOT/new/svc"

        # Default service (boot) and an explicitly named one.
        run_online_case basic "$NEW/dinit-check" "$NSOCK" "$ROOT/new" -- 
        run_online_case named "$NEW/dinit-check" "$NSOCK" "$ROOT/new" -- a
        run_online_case missing "$NEW/dinit-check" "$NSOCK" "$ROOT/new" -- nosuch

        # A variable that exists only in the daemon environment must be picked up online...
        run_online_case remote-env "$NEW/dinit-check" "$NSOCK" "$ROOT/new" -- hasvar
        # ...while a variable that exists only in the caller's environment must not be.
        run_online_case no-local-env "$NEW/dinit-check" "$NSOCK" "$ROOT/new" DIRVAR=/usr -- cmdvar
        run_online_case no-local-dep "$NEW/dinit-check" "$NSOCK" "$ROOT/new" DEPNAME=a -- probe
        # An empty substitution in a dependency name is an error, reported with the same text.
        run_online_case invalid-dep "$NEW/dinit-check" "$NSOCK" "$ROOT/new" -- probe
    fi
fi

echo
echo "check tests: $pass passed, $fail failed"
if [ $fail -ne 0 ]; then
    echo "failed:$failed_cases"
    exit 1
fi
exit 0