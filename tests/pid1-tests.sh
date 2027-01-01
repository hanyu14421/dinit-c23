#!/bin/bash
# PID 1 / system-manager mode tests.
#
# Both implementations are run as PID 1 inside a private user+PID+mount namespace:
#   - the namespace init is a tiny wrapper that bind-mounts a recording stub over
#     /usr/sbin/shutdown (so a "reboot" turns into a printed line instead of an
#     actual reboot of the host) and then exec()s dinit, which keeps PID 1;
#   - the harness outside the namespace drives the daemon over its control socket
#     and by sending signals.
#
# Every case compares the two implementations byte for byte after normalisation.
#
#   usage: bash tests/pid1-tests.sh [-v]
#   env:   DINIT_REF (reference bindir), DINIT_NEW (port bindir)
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
REF=${DINIT_REF:-}
if [ -z "$REF" ] || [ ! -x "$REF/dinit" ]; then
    echo "[SKIP] DINIT_REF is not set or has no dinit binary: this suite diffs against the reference" >&2
    exit 77
fi
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
ROOT="$HERE/pid1-out"
VERBOSE=${1:-}
EXTRAS=${EXTRAS:-}
STUB=/tmp/dinit-pid1-fake-shutdown

pass=0
fail=0
failed_cases=""

# The stub both prints and records its arguments. The record is authoritative: it is
# written by the stub itself, so it survives cases where the console output is lost
# (the daemon exec()s into it, and anything still buffered in the old process image is
# gone with it).
printf '#!/bin/sh\necho "SHUTDOWN-CALLED: $*"\necho "CALLED: $*" >> "${CALL_LOG:-/dev/null}"\n' > "$STUB"
chmod +x "$STUB"

norm() {
    sed -E -e 's/\[ ?[0-9]+ ?[0-9]+ ?\]/[ PID ]/g' \
           -e 's/(Process ID|pid|PID)[ :=]*[0-9]+/\1 N/g' \
           -e 's/0x[0-9a-f]+/0xADDR/g' \
           -e 's#/tmp/dinit-pid1-[a-z0-9]+-(ref|new)#/TMP#g' \
           -e 's/[0-9]{4}-[0-9]{2}-[0-9]{2}[ T][0-9:.]+//g' \
           -e 's/[0-9]+(\.[0-9]+)? ?(ms|s|sec|us)\b/N\1/g' \
           -e 's#/(ref|new)\.sock#/SOCK#g' \
           -e '/^dinit: Shutdown waiting on: .*/d'
}

# The line dropped by norm() above is a deliberate addition, not noise: the reference says
# nothing while a shutdown waits, so a hung stop script leaves the console silent. Cases that
# exercise a stalling shutdown therefore name it in the fourth argument of run_case, and the case
# fails if the port ever stops printing it - otherwise filtering it out here would quietly turn
# the addition into a removed feature.
NEW_ONLY_EXPECT=""

# run_case <name> <setup-fn> <actions-shell-snippet>
#   $D  = case dir (sd/ inside), $S = control socket, $B = bindir, $DPID = daemon pid (host view)
run_case() {
    local name=$1 setup=$2 actions=$3 want_new_only=${4:-}
    local dir="$ROOT/$name"
    rm -rf "$dir"
    mkdir -p "$dir/sd"
    "$setup" "$dir/sd"

    for impl in ref new; do
        local bindir="$REF"
        [ "$impl" = new ] && bindir="$NEW"
        local sock="$dir/$impl.sock"
        local wrapper="$dir/$impl-init.sh"
        cat > "$wrapper" <<EOF
#!/bin/bash
export CALL_LOG=$dir/$impl.calls
mount --bind $STUB /usr/sbin/shutdown || echo "MOUNT-FAILED"
exec $bindir/dinit -d $dir/sd -p $sock $EXTRAS
EOF
        chmod +x "$wrapper"

        rm -f "$dir/$impl.calls"
        ( env -u DINIT_REF -u DINIT_NEW \
              unshare -Urpfm bash "$wrapper" ) > "$dir/$impl.out" 2>&1 < /dev/null &
        local upid=$!

        # Wait for the control socket, then find the daemon's PID as seen by the host.
        local dpid=""
        for _ in $(seq 1 80); do
            [ -S "$sock" ] && break
            sleep 0.05
        done
        dpid=$(pgrep -f "dinit -d $dir/sd" | head -1)

        local D="$dir" S="$sock" B="$bindir" DPID="$dpid"
        ( eval "$actions" ) >> "$dir/$impl.out" 2>&1

        # Give the daemon a moment to reach its exit path, then tear the namespace down.
        for _ in $(seq 1 60); do
            kill -0 "$dpid" 2>/dev/null || break
            sleep 0.05
        done
        kill -9 "$dpid" 2>/dev/null
        wait "$upid" 2>/dev/null
        sleep 0.1

        [ -f "$dir/$impl.calls" ] && cat "$dir/$impl.calls" >> "$dir/$impl.out"
        norm < "$dir/$impl.out" > "$dir/$impl.norm"
    done

    local new_only_ok=1
    if [ -n "$want_new_only" ] && ! grep -qF -- "$want_new_only" "$dir/new.out"; then
        new_only_ok=0
    fi

    if [ $new_only_ok -eq 1 ] && diff -u "$dir/ref.norm" "$dir/new.norm" > "$dir/out.diff"; then
        pass=$((pass + 1)); echo "PASS pid1/$name"
    else
        fail=$((fail + 1)); failed_cases="$failed_cases $name"
        echo "FAIL pid1/$name"
        [ $new_only_ok -eq 0 ] && echo "    (the port-unique line is missing: $want_new_only)"
        [ -n "$VERBOSE" ] && sed -e 's/^/    /' "$dir/out.diff"
    fi
}

# --- service setups -------------------------------------------------------
setup_boot_only() { # boot (internal) and nothing else
    printf 'type = internal\n' > "$1/boot"
}
setup_boot_p1() {
    printf 'type = internal\n' > "$1/boot"
    printf 'type = process\ncommand = /bin/sleep 300\n' > "$1/p1"
}
setup_boot_fails() { # boot itself fails to start
    printf 'type = process\ncommand = /nonexistent/definitely-not-here\n' > "$1/boot"
}
setup_boot_fails_recovery() { # boot fails, a recovery service is available
    printf 'type = process\ncommand = /nonexistent/definitely-not-here\n' > "$1/boot"
    printf 'type = process\ncommand = /bin/sleep 300\n' > "$1/recovery"
}

# run_tty_case <name> <setup-fn> <keys>
#   same as run_case, but the daemon's stdin is a pseudo-terminal and <keys> are typed
#   at the boot-failure menu, one character per prompt.
run_tty_case() {
    local name=$1 setup=$2 keys=$3
    local dir="$ROOT/$name"
    rm -rf "$dir"; mkdir -p "$dir/sd"
    "$setup" "$dir/sd"

    for impl in ref new; do
        local bindir="$REF"
        [ "$impl" = new ] && bindir="$NEW"
        local sock="$dir/$impl.sock"
        local wrapper="$dir/$impl-init.sh"
        cat > "$wrapper" <<EOF
#!/bin/bash
export CALL_LOG=$dir/$impl.calls
mount --bind $STUB /usr/sbin/shutdown || echo "MOUNT-FAILED"
exec $bindir/dinit -d $dir/sd -p $sock $EXTRAS
EOF
        python3 "$HERE/pid1-pty.py" "$wrapper" "$keys" 15 > "$dir/$impl.out" 2>&1
        # The pty driver kills the namespace *outer* process; a dinit still running as
        # namespace PID 1 keeps its (bind-mounted) shutdown stub and its CALL_LOG, and can
        # append a stale "CALLED:" line to the next run. Kill it before moving on.
        pkill -f "dinit -d $dir/sd" 2>/dev/null
        [ -f "$dir/$impl.calls" ] && cat "$dir/$impl.calls" >> "$dir/$impl.out"
        norm < "$dir/$impl.out" > "$dir/$impl.norm"
    done

    if diff -u "$dir/ref.norm" "$dir/new.norm" > "$dir/out.diff"; then
        pass=$((pass + 1)); echo "PASS pid1/$name"
    else
        fail=$((fail + 1)); failed_cases="$failed_cases $name"
        echo "FAIL pid1/$name"
        [ -n "$VERBOSE" ] && sed -e 's/^/    /' "$dir/out.diff"
    fi
}

# --- cases ----------------------------------------------------------------
# 1. dinitctl shutdown -> HALT -> exec "shutdown --system -h"
run_case ctl-halt setup_boot_p1 '
    "$B/dinitctl" -p "$S" start p1 > /dev/null 2>&1
    sleep 0.3
    "$B/dinitctl" -p "$S" shutdown > /dev/null 2>&1
    sleep 0.5' "dinit: Shutdown waiting on: p1"

# 2. SIGINT (PID 1 semantics: reboot) -> exec "shutdown --system -r"
run_case sigint setup_boot_p1 '
    "$B/dinitctl" -p "$S" start p1 > /dev/null 2>&1
    sleep 0.3
    kill -INT "$DPID"
    sleep 0.5'

# 3. SIGQUIT (PID 1: immediate shutdown, no service rollback)
run_case sigquit setup_boot_p1 '
    "$B/dinitctl" -p "$S" start p1 > /dev/null 2>&1
    sleep 0.3
    kill -QUIT "$DPID"
    sleep 0.5'

# 4. SIGTERM (PID 1: halt)
run_case sigterm setup_boot_p1 '
    "$B/dinitctl" -p "$S" start p1 > /dev/null 2>&1
    sleep 0.3
    kill -TERM "$DPID"
    sleep 0.5'

# 5. all services gone with no shutdown issued, stdin not a terminal -> "Halting."
run_case bootfail-notty setup_boot_only '
    sleep 1.0'

# 6. boot service fails to start -> same boot-failure path
run_case bootfail-startfail setup_boot_fails '
    sleep 1.0'

# 7. boot failure, answer the menu with 's' (restart boot sequence) then 'p' (power off)
run_tty_case menu-s-then-p setup_boot_fails "sp"

# 8. invalid key re-prompts, then 'r' (reboot)
run_tty_case menu-invalid-reboot setup_boot_fails "xr"

# 9. menu 'e' with a recovery service present: it is started, no shutdown is issued and the
#    daemon keeps running with the recovery service active instead of leaving the menu.
run_tty_case menu-e-recovery setup_boot_fails_recovery "e"

# 10. menu 'e' without a recovery service: "Unable to start recovery service." and the prompt
#     comes back; 'p' then powers off.
run_tty_case menu-e-missing setup_boot_fails "ep"

# 11. --auto-recovery: on boot failure the recovery service is started without asking, so the
#     daemon must not reach the halt path and must not prompt at all.
EXTRAS="-r"
run_case auto-recovery setup_boot_fails_recovery '
    sleep 1.0
    "$B/dinitctl" -p "$S" status recovery
    sleep 0.3'
EXTRAS=""

# 12. --auto-recovery with no recovery service: upstream throws service_not_found straight out
#     of its catch(std::exception&) block, so dinit dies with the "unexpected error during
#     initialisation" message. Nasty, but it is the reference behaviour.
EXTRAS="-r"
run_case auto-recovery-missing setup_boot_fails '
    sleep 1.0'
EXTRAS=""

echo "----"
echo "passed: $pass  failed: $fail"
[ -n "$failed_cases" ] && echo "failed cases:$failed_cases"
[ "$fail" -eq 0 ]