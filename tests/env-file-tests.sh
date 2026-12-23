#!/bin/bash
# Environment-file read failures.
#
# The env file is read in a loop; an ordinary file either reads cleanly or fails before any
# byte arrives, so the "read some, then fail" branch can only be reached by injecting an
# error. tests/read-inject.c is an LD_PRELOAD shim that does exactly that for one file
# (matched by path) after a byte budget. Upstream fa3f407 fixed the C++ daemon, which used to
# ignore a failure to open and to die on a failure to read; the branch under test is that a
# failed read is a failure, not an end of file.
#
#   usage: bash tests/env-file-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default meson-glibc)

set -u

HERE=$(dirname "$0")
ROOT="$(cd "$HERE" && pwd)/env-file-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
VERBOSE=${1:-}

pass=0
fail=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS envfile/$1"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL envfile/$1: $2"
    [ -n "$VERBOSE" ] && [ -n "${3:-}" ] && sed -e 's/^/    /' "$3"
}

rm -rf "$ROOT"
mkdir -p "$ROOT"

CC=${CC:-cc}
LIB="$ROOT/libreadfail.so"
if ! "$CC" -shared -fPIC -O1 -g -o "$LIB" "$HERE/read-inject.c" -ldl 2> "$ROOT/cc.log"; then
    echo "SKIP envfile: cannot build the read-injection shim"
    sed -e 's/^/    /' "$ROOT/cc.log"
    exit 77
fi

# An env file big enough to need several reads, with the interesting variable first.
make_envfile() {
    local f=$1
    printf 'ENVFILE_FIRST=visible\n' > "$f"
    local i
    for i in $(seq 1 300); do printf 'PAD%03d=%s\n' "$i" "$(printf 'x%.0s' $(seq 1 20))" >> "$f"; done
}

make_svc() {
    local d=$1
    rm -rf "$d"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sh -c "echo first=$ENVFILE_FIRST > %s/seen; sleep 30"\n' "$d" > "$d/svc/app"
}

# ---------------------------------------------------------------------------
# 1. clean file: dinit-check accepts it (the refusals must not over-reach)
# ---------------------------------------------------------------------------
case_check_clean() {
    local f="$ROOT/clean.env"
    make_envfile "$f"
    local out rc
    out=$("$NEW/dinit-check" --env-file "$f" -d "$ROOT" 2>&1); rc=$?
    # No service descriptions here: dinit-check reports them, but the env file itself must not
    # produce a read error.
    case $out in
        *"error reading environment file"*) bad check-clean "clean env file produced an error: $out" ;;
        *) ok check-clean ;;
    esac
}

# ---------------------------------------------------------------------------
# 2. read error mid-file: dinit-check must fail and say so
# ---------------------------------------------------------------------------
case_check_read_error() {
    local f="$ROOT/broken.env"
    make_envfile "$f"
    local out rc
    out=$(LD_PRELOAD="$LIB" READFAIL_MATCH=broken.env READFAIL_AFTER=40 \
        "$NEW/dinit-check" --env-file "$f" -d "$ROOT" 2>&1); rc=$?
    if [ $rc -eq 0 ]; then
        bad check-read-error "a failed read exited 0 ($out)"; return
    fi
    case $out in
        *"error reading environment file"*) ;;
        *) bad check-read-error "no read-error message: $out"; return ;;
    esac
    ok check-read-error
}

# ---------------------------------------------------------------------------
# 3. daemon: a failed read is reported and the services are not started
# ---------------------------------------------------------------------------
case_daemon_read_error() {
    local d="$ROOT/daemon-broken"
    make_svc "$d"
    local f="$d/envfail.env"
    make_envfile "$f"

    local out rc
    out=$(cd /tmp && LD_PRELOAD="$LIB" READFAIL_MATCH=envfail.env READFAIL_AFTER=40 \
        timeout 10 "$NEW/dinit" -d "$d/svc" -p "$d/sock" -u --env-file "$f" app 2>&1 < /dev/null); rc=$?

    if [ $rc -eq 0 ]; then
        bad daemon-read-error "daemon exited 0 after a failed env read ($out)"; return
    fi
    case $out in
        *"Cannot read environment file"*) ;;
        *) bad daemon-read-error "no 'Cannot read environment file' message: $out"; return ;;
    esac
    # The errno text comes from strerror(), i.e. from the libc, not from us: glibc spells EIO
    # "Input/output error" and musl spells it "I/O error". Accepting both is the point -- what is
    # being checked is that the read failure carries an errno at all, not which libc is installed.
    case $out in
        *"Input/output error"*|*"I/O error"*) ;;
        *) bad daemon-read-error "the message did not carry the read error: $out"; return ;;
    esac
    if [ -e "$d/seen" ]; then
        bad daemon-read-error "the service ran despite the broken environment file"; return
    fi
    ok daemon-read-error
}

# ---------------------------------------------------------------------------
# 4. daemon: a clean file still reaches the services
# ---------------------------------------------------------------------------
case_daemon_clean() {
    local d="$ROOT/daemon-clean"
    make_svc "$d"
    local f="$d/good.env"
    make_envfile "$f"

    ( cd /tmp && setsid "$NEW/dinit" -d "$d/svc" -p "$d/sock" -u --env-file "$f" > "$d/log" 2>&1 < /dev/null & )
    local i
    for i in $(seq 1 60); do [ -S "$d/sock" ] && break; sleep 0.05; done
    if [ ! -S "$d/sock" ]; then bad daemon-clean "daemon did not come up"; return; fi

    "$NEW/dinitctl" -p "$d/sock" start app > /dev/null 2>&1
    for i in $(seq 1 60); do [ -s "$d/seen" ] && break; sleep 0.05; done
    "$NEW/dinitctl" -p "$d/sock" shutdown > /dev/null 2>&1

    if ! grep -q 'first=visible' "$d/seen" 2>/dev/null; then
        bad daemon-clean "the variable from the env file never reached the service" "$d/log"
        pkill -f "$d/sock" 2>/dev/null
        return
    fi
    ok daemon-clean
}


# ---------------------------------------------------------------------------
# 5. daemon: "!clear" + "!import" really narrows the child environment
# ---------------------------------------------------------------------------
# The directives used to be dropped without a word, so a service whose env file said
# "!clear" got the whole parent environment anyway. This starts the daemon with a marker
# variable in its own environment, writes an env file that clears and re-imports only one
# name, and asserts that the service sees the imported one and *not* the inherited marker.
case_daemon_clear_import() {
    local d="$ROOT/daemon-clear"
    rm -rf "$d"
    mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sh -c "env > %s/seen; sleep 30"\n' "$d" > "$d/svc/app"

    local f="$d/clear.env"
    printf '!clear\n!import ENVFILE_KEEP\nENVFILE_SET=set-by-file\n' > "$f"

    ( cd /tmp && ENVFILE_DROP=inherited-marker ENVFILE_KEEP=kept \
        setsid "$NEW/dinit" -d "$d/svc" -p "$d/sock" -u --env-file "$f" \
        > "$d/log" 2>&1 < /dev/null & )
    local i
    for i in $(seq 1 60); do [ -S "$d/sock" ] && break; sleep 0.05; done
    if [ ! -S "$d/sock" ]; then bad daemon-clear-import "daemon did not come up"; return; fi

    "$NEW/dinitctl" -p "$d/sock" start app > /dev/null 2>&1
    for i in $(seq 1 60); do [ -s "$d/seen" ] && break; sleep 0.05; done
    "$NEW/dinitctl" -p "$d/sock" shutdown > /dev/null 2>&1

    if [ ! -s "$d/seen" ]; then
        bad daemon-clear-import "the service never ran" "$d/log"; pkill -f "$d/sock" 2>/dev/null; return
    fi
    if ! grep -qx 'ENVFILE_KEEP=kept' "$d/seen"; then
        bad daemon-clear-import "'!import' did not pass ENVFILE_KEEP through" "$d/seen"
        pkill -f "$d/sock" 2>/dev/null; return
    fi
    if ! grep -qx 'ENVFILE_SET=set-by-file' "$d/seen"; then
        bad daemon-clear-import "the variable set by the file is missing" "$d/seen"
        pkill -f "$d/sock" 2>/dev/null; return
    fi
    if grep -q '^ENVFILE_DROP=' "$d/seen"; then
        bad daemon-clear-import "'!clear' did not drop the inherited environment" "$d/seen"
        pkill -f "$d/sock" 2>/dev/null; return
    fi
    ok daemon-clear-import
}

case_check_clean
case_check_read_error
case_daemon_read_error
case_daemon_clean
case_daemon_clear_import

echo "----"
echo "passed: $pass  failed: $fail"
[ -n "$failed_cases" ] && echo "failed cases:$failed_cases"
[ "$fail" -eq 0 ]
