#!/bin/bash
# dinitctl enable/disable tests.
#
# enable/disable is the only dinitctl command that both edits the file system *and* has to
# talk to the running daemon: the waits-for.d symlink is what a future boot reads, but the
# live service record has to learn the dependency too, otherwise "dinitctl enable" looks
# successful and has no effect until the next reload. Neither the file side nor the protocol
# side is visible in any other suite.
#
# Cases marked "propagates" are checked behaviourally: after enabling, starting 'boot' must
# actually start the newly enabled service.
#
#   usage: bash tests/dinitctl-enable-tests.sh [-v]
#   env:   DINIT_NEW (port bindir, default build/glibc), DINIT_REF (reference bindir,
#          optional: exit statuses are then compared side by side)

set -u

# Absolute: the cases run service processes, which inherit working_dir = the description
# directory, but some of them also write files (and compare paths) relative to $ROOT. With a
# relative $HERE ("sh tests/...") those paths resolve against a different directory than the one
# the case checks, so the same suite passes when meson runs it (meson passes an absolute script
# path) and fails when it is run by hand. Anchoring HERE once makes the suite independent of how
# it was invoked.
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT="$HERE/dinitctl-out"
NEW=${DINIT_NEW:-$HERE/../meson-glibc}
REF=${DINIT_REF:-}
VERBOSE=${1:-}

pass=0
fail=0
skipped=0
failed_cases=""

ok() { pass=$((pass + 1)); echo "PASS enable/$1"; }
# A case whose premise cannot be established here is not a pass and not a failure: saying which
# one was skipped and why is the only honest option.
skip() { skipped=$((skipped + 1)); echo "SKIP enable/$1: $2"; }
bad() {
    fail=$((fail + 1))
    failed_cases="$failed_cases $1"
    echo "FAIL enable/$1: $2"
    [ -n "$VERBOSE" ] && [ -n "${3:-}" ] && sed -e 's/^/    /' "$3"
}

# A service directory with 'boot' (internal, waits-for.d = wf.d) and two process services.
make_dirs() {
    local d=$1
    rm -rf "$d"
    mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/svc1"
}

start_daemon() {
    local d=$1 bindir=$2
    setsid "$bindir/dinit" -d "$d/svc" -p "$d/sock" > "$d/log" 2>&1 < /dev/null &
    DAEMON_PID=$!
    for _ in $(seq 1 60); do [ -S "$d/sock" ] && return 0; sleep 0.05; done
    return 1
}

stop_daemon() {
    local d=$1 bindir=$2
    "$bindir/dinitctl" -p "$d/sock" shutdown > /dev/null 2>&1
    for _ in $(seq 1 40); do kill -0 "$DAEMON_PID" 2>/dev/null || break; sleep 0.05; done
    kill -9 "$DAEMON_PID" 2>/dev/null
    wait "$DAEMON_PID" 2>/dev/null
}

# ---------------------------------------------------------------------------
# an absolute waits-for.d is absolute, not a path under the service directory
#
# The loader honours an absolute dependency directory as absolute, so a dinitctl that
# prefixes the service directory writes the link somewhere the daemon never reads - at
# best the enable fails, at worst it edits an unrelated tree that happens to exist.
# ---------------------------------------------------------------------------
case_absolute_waits_for_d() {
    local d="$ROOT/absd"
    rm -rf "$d"
    mkdir -p "$d/svc" "$d/deps"
    printf 'type = internal\nwaits-for.d = %s\n' "$d/deps" > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/network"

    local out rc
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable --from boot network 2>&1); rc=$?
    if [ $rc -ne 0 ]; then bad absolute-waits-for-d "enable exited $rc: $out"; return; fi
    if [ ! -L "$d/deps/network" ]; then
        bad absolute-waits-for-d "link not created in the absolute directory"; return
    fi
    # The prefixed tree the old code looked for must not have been created either.
    if [ -e "$d/svc/$d/deps/network" ]; then
        bad absolute-waits-for-d "link was created under the service directory"; return
    fi

    # Same link target as the reference, when one is available.
    if [ -n "$REF" ]; then
        local rd="$ROOT/absd-ref"
        rm -rf "$rd"; mkdir -p "$rd/svc" "$rd/deps"
        printf 'type = internal\nwaits-for.d = %s\n' "$rd/deps" > "$rd/svc/boot"
        printf 'type = process\ncommand = /bin/sleep 30\n' > "$rd/svc/network"
        "$REF/dinitctl" -d "$rd/svc" --offline enable --from boot network > /dev/null 2>&1
        if [ "$(readlink "$d/deps/network")" != "$(readlink "$rd/deps/network")" ]; then
            bad absolute-waits-for-d \
                "target new=[$(readlink "$d/deps/network")] ref=[$(readlink "$rd/deps/network")]"
            return
        fi
    fi

    out=$("$NEW/dinitctl" -d "$d/svc" --offline disable --from boot network 2>&1); rc=$?
    if [ $rc -ne 0 ] || [ -e "$d/deps/network" ]; then
        bad absolute-waits-for-d "disable rc=$rc did not remove the link: $out"; return
    fi
    ok absolute-waits-for-d
}

# ---------------------------------------------------------------------------
# 1. online enable must reach the running daemon, not just the directory
# ---------------------------------------------------------------------------
case_online_propagates() {
    local d="$ROOT/online"
    make_dirs "$d"
    start_daemon "$d" "$NEW" || { bad online-propagates "daemon did not come up"; return; }

    local out rc state
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable foo 2>&1); rc=$?
    if [ $rc -ne 0 ]; then
        bad online-propagates "enable exited $rc" <<< "$out"; return
    fi
    if [ ! -L "$d/svc/wf.d/foo" ]; then
        bad online-propagates "waits-for.d/foo link was not created"; return
    fi

    # The point of the case: boot is already started, so only the control protocol can make
    # the daemon start the new dependency.
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    for _ in $(seq 1 40); do
        "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && break
        sleep 0.05
    done
    state=$("$NEW/dinitctl" -p "$d/sock" is-started foo 2>&1); rc=$?

    stop_daemon "$d" "$NEW"
    if [ $rc -eq 0 ]; then ok online-propagates
    else bad online-propagates "enabled dependency never started (is-started foo: $state)"; fi
}

# ---------------------------------------------------------------------------
# 2. --offline must only touch the directory (documented difference in behaviour)
# ---------------------------------------------------------------------------
case_offline_does_not_propagate() {
    local d="$ROOT/offline"
    make_dirs "$d"
    start_daemon "$d" "$NEW" || { bad offline-no-propagate "daemon did not come up"; return; }

    local rc
    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then bad offline-no-propagate "offline enable exited $rc"; stop_daemon "$d" "$NEW"; return; fi
    if [ ! -L "$d/svc/wf.d/foo" ]; then bad offline-no-propagate "link was not created"; stop_daemon "$d" "$NEW"; return; fi

    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    sleep 0.2
    "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1; rc=$?
    stop_daemon "$d" "$NEW"
    # The daemon only learns about the dependency on the next load, so foo must still be down.
    if [ $rc -ne 0 ]; then ok offline-no-propagate
    else bad offline-no-propagate "--offline enable reached the daemon (it must not)"; fi
}

# ---------------------------------------------------------------------------
# 3. disable removes the link; online disable also survives the daemon reply
# ---------------------------------------------------------------------------

# Make $1 refuse new entries, and *verify* it does. Two environments need different tools:
#   - an unprivileged user: chmod 0555 is enough;
#   - uid 0: the permission bits do not apply to us at all, so the only way to get a real EACCES
#     is a read-only mount (that one the kernel enforces for root too).
# The probe afterwards is what matters: asserting on "chmod succeeded" is how this case passed on
# a machine without root and then reported "disable succeeded on an unwritable directory" on
# Alpine, where the suite runs as root. If neither works, the caller skips.
UNWRITABLE_MOUNT=""
make_unwritable() {
    local dir=$1
    UNWRITABLE_MOUNT=""
    if [ "$(id -u)" != 0 ]; then
        chmod 555 "$dir" || return 1
    else
        mount -t tmpfs -o size=1m,ro tmpfs "$dir" 2>/dev/null || return 1
        UNWRITABLE_MOUNT=$dir
    fi
    if ( : > "$dir/.write-probe" ) 2>/dev/null; then
        rm -f "$dir/.write-probe"
        restore_writable "$dir"
        return 1
    fi
    return 0
}

restore_writable() {
    local dir=$1
    if [ -n "$UNWRITABLE_MOUNT" ] && [ "$UNWRITABLE_MOUNT" = "$dir" ]; then
        umount "$dir" 2>/dev/null
        UNWRITABLE_MOUNT=""
    else
        chmod 755 "$dir" 2>/dev/null
    fi
}


case_disable() {
    local d="$ROOT/disable"
    make_dirs "$d"
    : > "$d/svc/wf.d/foo"
    start_daemon "$d" "$NEW" || { bad disable "daemon did not come up"; return; }

    local rc
    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then bad disable "disable exited $rc"; stop_daemon "$d" "$NEW"; return; fi
    if [ -e "$d/svc/wf.d/foo" ] || [ -L "$d/svc/wf.d/foo" ]; then
        bad disable "dependency entry still exists"; stop_daemon "$d" "$NEW"; return
    fi
    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo > /dev/null 2>&1; rc=$?
    stop_daemon "$d" "$NEW"
    if [ $rc -eq 0 ]; then bad disable "disabling a non-enabled service succeeded"
    else ok disable; fi
}

# ---------------------------------------------------------------------------
# 3c. The lines enable/disable prints are upstream's, word for word
# ---------------------------------------------------------------------------
# Exit statuses are compared in case_ref_parity; this one is about the text, which is what a
# script greps and what a user reads. Needs the reference bindir to compare against.
case_output_wording() {
    if [ -z "$REF" ]; then skip output-wording "no DINIT_REF bindir"; return; fi
    local side label out_ref out_new rc_ref rc_new d
    # One fixture per binary: they must not see each other's dependency entry, or the second
    # one reports "already enabled" instead of the line under test.
    for side in ref new; do
        for label in enable disable disable-missing; do
            d="$ROOT/w-$side-$label"
            rm -rf "$d"; mkdir -p "$d/svc/wf.d"
            printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
            printf 'type = internal\n' > "$d/svc/foo"
        done
    done

    out_ref=$("$REF/dinitctl" -d "$ROOT/w-ref-enable/svc" --offline enable foo 2>&1); rc_ref=$?
    out_new=$("$NEW/dinitctl" -d "$ROOT/w-new-enable/svc" --offline enable foo 2>&1); rc_new=$?
    if [ "$out_ref" != "$out_new" ] || [ $rc_ref -ne $rc_new ]; then
        bad output-wording "enable: ref=[$out_ref] rc=$rc_ref new=[$out_new] rc=$rc_new"; return
    fi

    # disable needs an entry to remove; create it with the matching binary, then disable it.
    "$REF/dinitctl" -d "$ROOT/w-ref-disable/svc" --offline enable foo > /dev/null 2>&1
    "$NEW/dinitctl" -d "$ROOT/w-new-disable/svc" --offline enable foo > /dev/null 2>&1
    out_ref=$("$REF/dinitctl" -d "$ROOT/w-ref-disable/svc" --offline disable foo 2>&1); rc_ref=$?
    out_new=$("$NEW/dinitctl" -d "$ROOT/w-new-disable/svc" --offline disable foo 2>&1); rc_new=$?
    if [ "$out_ref" != "$out_new" ] || [ $rc_ref -ne $rc_new ]; then
        bad output-wording "disable: ref=[$out_ref] rc=$rc_ref new=[$out_new] rc=$rc_new"; return
    fi

    # Nothing to disable: the message names the path, so normalise the fixture root first.
    out_ref=$("$REF/dinitctl" -d "$ROOT/w-ref-disable-missing/svc" --offline disable foo 2>&1); rc_ref=$?
    out_new=$("$NEW/dinitctl" -d "$ROOT/w-new-disable-missing/svc" --offline disable foo 2>&1); rc_new=$?
    out_ref=$(printf '%s\n' "$out_ref" | sed -e "s|$ROOT/w-ref-disable-missing/|D/|g")
    out_new=$(printf '%s\n' "$out_new" | sed -e "s|$ROOT/w-new-disable-missing/|D/|g")
    if [ "$out_ref" != "$out_new" ] || [ $rc_ref -ne $rc_new ]; then
        bad output-wording "disable-missing: ref=[$out_ref] rc=$rc_ref new=[$out_new] rc=$rc_new"; return
    fi
    ok output-wording
}

# ---------------------------------------------------------------------------
# 4. "name@arg": the entry carries the argument, the target must not
# ---------------------------------------------------------------------------
case_service_arg() {
    local d="$ROOT/arg"
    make_dirs "$d"
    "$NEW/dinitctl" -d "$d/svc" --offline enable 'svc1@hello' > /dev/null 2>&1 || {
        bad service-arg "enable svc1@hello failed"; return; }

    if [ ! -L "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg "entry name lost the argument"; return
    fi
    # The target is cosmetic to dinit, but a target naming "svc1@hello" would be a dangling
    # link: the argument is not part of the description file name.
    if [ ! -e "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg "link target does not resolve to the description file ($(readlink "$d/svc/wf.d/svc1@hello"))"
        return
    fi
    ok service-arg
}

# ---------------------------------------------------------------------------
# 5. refusals: fixed dependency, missing waits-for.d, over-long name
# ---------------------------------------------------------------------------
case_refusals() {
    local d="$ROOT/refuse"
    local rc

    # fixed dependency already present -> enable is meaningless
    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\nwaits-for = foo\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    "$NEW/dinitctl" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -eq 0 ] || [ -L "$d/svc/wf.d/foo" ]; then
        bad refuse-fixed-dep "enable with a fixed dependency exited $rc"; return
    fi

    # no waits-for.d in the 'from' service -> nowhere to put the link
    rm -rf "$d"; mkdir -p "$d/svc"
    printf 'type = internal\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    "$NEW/dinitctl" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -eq 0 ]; then bad refuse-no-waits-for-d "enable without waits-for.d exited 0"; return; fi

    # over-long service name: refuse, and leave no (silently truncated) entry behind
    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    local long
    long=$(printf 'x%.0s' $(seq 1 4000))
    printf 'type = process\ncommand = /bin/true\n' 2>/dev/null > "$d/svc/$long"
    "$NEW/dinitctl" -d "$d/svc" --offline enable "$long" > /dev/null 2>&1; rc=$?
    if [ $rc -eq 0 ]; then bad refuse-long-name "over-long name was accepted"; return; fi
    if [ -n "$(ls -A "$d/svc/wf.d")" ]; then
        bad refuse-long-name "a truncated dependency entry was left behind"; return
    fi

    ok refusals
}

# ---------------------------------------------------------------------------
# 5b. the description is read by the loader: @include is followed, variables are
#     expanded, '@meta enable-via' is honoured, and broken descriptions block the edit
# ---------------------------------------------------------------------------
case_loader_parse() {
    local d="$ROOT/parse"
    local rc out

    # '@include' supplies waits-for.d (the including file does not set it). A text scan would
    # report "no waits-for.d directory specified"; the loader finds it and the link must land
    # in the included directory.
    rm -rf "$d"; mkdir -p "$d/svc/wf.d" "$d/svc/inc" "$d/svc/other.d"
    printf 'type = internal\n@include inc/extra\n' > "$d/svc/boot"
    printf 'waits-for.d = other.d\n' > "$d/svc/inc/extra"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -ne 0 ]; then bad include-waits-for-d "enable exited $rc: $out"; return; fi
    if [ ! -L "$d/svc/other.d/foo" ]; then
        bad include-waits-for-d "link was not created in the included waits-for.d (other.d)"; return
    fi
    if [ -n "$(ls -A "$d/svc/wf.d")" ]; then
        bad include-waits-for-d "an entry leaked into wf.d, which the description does not name"; return
    fi

    # A broken description must stop the edit: the loader reports the error and nothing is
    # written. (The old scanner never noticed, and would have built the link anyway.)
    rm -rf "$d"; mkdir -p "$d/svc/wf.d" "$d/svc/inc"
    printf 'type = internal\nwaits-for.d = wf.d\n@include inc/extra\n' > "$d/svc/boot"
    printf 'type = nonsense\n' > "$d/svc/inc/extra"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -eq 0 ]; then bad broken-description "enable with a broken include exited 0: $out"; return; fi
    case $out in
        *"error in service description"*) ;;
        *) bad broken-description "no description error reported: $out"; return ;;
    esac
    if [ -n "$(ls -A "$d/svc/wf.d")" ]; then
        bad broken-description "a dependency entry was written despite the error"; return
    fi

    # '@meta enable-via <service>' picks the default holder instead of "boot".
    rm -rf "$d"; mkdir -p "$d/svc/wf.d" "$d/svc/bar.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = internal\nwaits-for.d = bar.d\n' > "$d/svc/bar"
    printf 'type = process\ncommand = /bin/sleep 30\n@meta enable-via bar\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -ne 0 ]; then bad meta-enable-via "enable exited $rc: $out"; return; fi
    if [ ! -L "$d/svc/bar.d/foo" ]; then
        bad meta-enable-via "the dependency did not go to the '@meta enable-via' service"; return
    fi
    if [ -n "$(ls -A "$d/svc/wf.d")" ]; then
        bad meta-enable-via "the dependency also went to boot"; return
    fi

    # Malformed '@meta enable-via' is an error, not a silent fallback to boot.
    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n@meta enable-via\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -eq 0 ]; then bad meta-malformed "malformed '@meta enable-via' was accepted: $out"; return; fi
    case $out in
        *"enable-via"*) ;;
        *) bad meta-malformed "the error does not mention enable-via: $out"; return ;;
    esac

    # '@meta enable-via' must name a plain service. 'holder@inst' is refused: the entry would
    # have to go into the waits-for.d of the template's description, which every instance
    # shares, so the argument could not be honoured. Upstream refuses the value too (its
    # reader stops at '@' and reports the directive as malformed); accepting it would silently
    # drop the argument.
    rm -rf "$d"; mkdir -p "$d/svc/wf.d" "$d/svc/hold.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = internal\nwaits-for.d = hold.d\n' > "$d/svc/hold"
    printf 'type = process\ncommand = /bin/sleep 30\n@meta enable-via hold@inst\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -eq 0 ]; then bad meta-arg "enable-via with a service argument was accepted: $out"; return; fi
    case $out in
        *"enable-via"*) ;;
        *) bad meta-arg "the error does not mention enable-via: $out"; return ;;
    esac
    if [ -n "$(ls -A "$d/svc/hold.d")" ] || [ -n "$(ls -A "$d/svc/wf.d")" ]; then
        bad meta-arg "a dependency entry was written for a refused directive"; return
    fi

    # The same directive with '=' in it ('@meta enable-via = hold') is malformed as well.
    printf 'type = process\ncommand = /bin/sleep 30\n@meta enable-via = hold\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -eq 0 ]; then bad meta-equals "'@meta enable-via = hold' was accepted: $out"; return; fi

    # Two waits-for.d values: upstream refuses to guess which one to use.
    rm -rf "$d"; mkdir -p "$d/svc/wf.d" "$d/svc/wf2.d"
    printf 'type = internal\nwaits-for.d = wf.d\nwaits-for.d = wf2.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
    if [ $rc -eq 0 ]; then bad multiple-waits-for-d "two waits-for.d values were accepted: $out"; return; fi
    case $out in
        *"multiple waits-for.d"*) ;;
        *) bad multiple-waits-for-d "error does not mention multiple waits-for.d: $out"; return ;;
    esac

    # A plain description still works (the loader path must not over-reject).
    make_dirs "$d"
    "$NEW/dinitctl" -d "$d/svc" --offline enable foo > /dev/null 2>&1 || {
        bad loader-plain "plain description was refused"; return; }
    if [ ! -L "$d/svc/wf.d/foo" ]; then bad loader-plain "plain description wrote no entry"; return; fi

    ok loader-parse
}

# ---------------------------------------------------------------------------
# 5c. online variable expansion: $WFD resolves against the *daemon's* environment
# ---------------------------------------------------------------------------
case_online_env_expand() {
    local d="$ROOT/online-env"
    local rc out

    rm -rf "$d"; mkdir -p "$d/svc/wf.d" "$d/svc/wfd_from_daemon"
    printf 'type = internal\nwaits-for.d = $WFD\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    start_daemon "$d" "$NEW" || { bad online-env-expand "daemon did not come up"; return; }

    "$NEW/dinitctl" -p "$d/sock" setenv WFD=wfd_from_daemon > /dev/null 2>&1
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable foo 2>&1); rc=$?
    stop_daemon "$d" "$NEW"

    if [ $rc -ne 0 ]; then bad online-env-expand "enable exited $rc: $out"; return; fi
    if [ ! -L "$d/svc/wfd_from_daemon/foo" ]; then
        bad online-env-expand "the link did not go to the daemon's \$WFD directory"; return
    fi
    ok online-env-expand
}

# ---------------------------------------------------------------------------
# 5d. disable acts on the status that came back with the command
#
# Two things have to happen that the bare ACK cannot show: the stop has to be waited for, and a
# service that is not stopping (still needed elsewhere) has to be reported as such. Both need
# the target status *as of the dependency change*, which protocol v7 returns in the same reply.
# ---------------------------------------------------------------------------
# $1 is an optional protocol ceiling for dinitctl (empty = current protocol).
case_disable_stop_semantics() {
    local proto=${1:-}
    local d="$ROOT/disable-stop${proto:+-v$proto}"
    local rc out t0 t1 started

    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    # Scripted so the stop takes a measurable 0.5s: without the wait, "disable" returns while
    # foo is still stopping and is-started would still succeed.
    # The daemon may run with a different working directory, so the script paths must be absolute.
    local abst
    abst=$(cd "$d" && pwd)
    printf '#!/bin/sh\nexit 0\n' > "$d/start.sh"
    printf '#!/bin/sh\nsleep 0.5\nexit 0\n' > "$d/stop.sh"
    chmod +x "$d/start.sh" "$d/stop.sh"
    printf 'type = scripted\ncommand = %s\nstop-command = %s\n' "$abst/start.sh" "$abst/stop.sh" \
        > "$d/svc/foo"
    : > "$d/svc/wf.d/foo"

    start_daemon "$d" "$NEW" || { bad disable-waits-stop "daemon did not come up"; return; }
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    for _ in $(seq 1 60); do
        "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && break
        sleep 0.05
    done
    if ! "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1; then
        bad disable-waits-stop "foo did not start"; stop_daemon "$d" "$NEW"; return
    fi

    t0=$(date +%s%N)
    out=$(DINITCTL_CP_VERSION_MAX=$proto "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo 2>&1)
    rc=$?
    t1=$(date +%s%N)
    "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1; started=$?
    local elapsed_ms=$(( (t1 - t0) / 1000000 ))

    stop_daemon "$d" "$NEW"
    local label=disable-waits-stop${proto:+-v$proto}
    if [ $rc -ne 0 ]; then bad $label "disable exited $rc: $out"; return; fi
    if [ $started -eq 0 ]; then
        bad $label "disable returned while foo was still started"; return
    fi
    if [ $elapsed_ms -lt 300 ]; then
        bad $label "disable returned in ${elapsed_ms}ms, before foo's stop completed"; return
    fi
    ok $label
}

# A service that another started service still waits for must not be stopped by disabling one
# of its links; dinitctl says so instead of waiting for a stop that will not happen.
case_disable_reports_not_stopping() {
    local d="$ROOT/disable-note"
    local rc out

    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    printf 'type = process\ncommand = /bin/sleep 30\nwaits-for = foo\n' > "$d/svc/holder"
    : > "$d/svc/wf.d/foo"

    start_daemon "$d" "$NEW" || { bad disable-not-stopping "daemon did not come up"; return; }
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    "$NEW/dinitctl" -p "$d/sock" start holder > /dev/null 2>&1

    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo 2>&1); rc=$?
    local still=1
    "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && still=0
    stop_daemon "$d" "$NEW"

    if [ $rc -ne 0 ]; then bad disable-not-stopping "disable exited $rc: $out"; return; fi
    case "$out" in
        *"not stopping"*) ;;
        *) bad disable-not-stopping "no note about the service still being needed: $out"; return ;;
    esac
    if [ $still -ne 0 ]; then bad disable-not-stopping "foo was stopped despite holder waiting for it"; return; fi
    ok disable-not-stopping
}

# ---------------------------------------------------------------------------
# 5e. a failed file system side must not leave the daemon and the disk disagreeing
#
# The two halves of enable/disable (the waits-for.d entry and the live dependency) must move
# together. If the entry cannot be written/removed, the command has to fail *without* having
# touched the daemon - otherwise the user gets "disable failed" while the service is already
# off, and the next start quietly turns it back on (or vice versa).
# ---------------------------------------------------------------------------
case_disable_fs_failure() {
    local d="$ROOT/disable-fail"
    local rc out started

    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    : > "$d/svc/wf.d/foo"
    start_daemon "$d" "$NEW" || { bad disable-fs-failure "daemon did not come up"; return; }
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    for _ in $(seq 1 60); do
        "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && break
        sleep 0.05
    done

    if ! make_unwritable "$d/svc/wf.d"; then
        skip disable-fs-failure "cannot make a directory unwritable here (uid $(id -u))"
        stop_daemon "$d" "$NEW"
        return
    fi
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo 2>&1); rc=$?
    sleep 0.2
    "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1; started=$?
    restore_writable "$d/svc/wf.d"

    if [ $rc -eq 0 ]; then bad disable-fs-failure "disable succeeded on an unwritable directory"; stop_daemon "$d" "$NEW"; return; fi
    if [ ! -e "$d/svc/wf.d/foo" ]; then
        bad disable-fs-failure "the dependency entry is gone after a failed disable"; stop_daemon "$d" "$NEW"; return
    fi
    # Upstream order: the daemon was told first, so the dependency is gone for this boot and foo
    # may stop; the entry that survives is only what the next boot would read.
    if [ $started -eq 0 ]; then
        bad disable-fs-failure "the daemon kept the dependency although it was told to drop it" \
                <<< "$out"
        stop_daemon "$d" "$NEW"; return
    fi
    case $out in
        *"note: service was disabled for now; persistent disable failed."*) ;;
        *)  bad disable-fs-failure "the note about the persistent half is missing" <<< "$out"
            stop_daemon "$d" "$NEW"; return ;;
    esac

    # Once the directory is writable again the same command must finish the job.
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable foo 2>&1); rc=$?
    local gone=0
    [ -e "$d/svc/wf.d/foo" ] || [ -L "$d/svc/wf.d/foo" ] || gone=1
    stop_daemon "$d" "$NEW"
    if [ $rc -ne 0 ]; then bad disable-fs-failure "retry failed: $out"; return; fi
    if [ $gone -ne 1 ]; then bad disable-fs-failure "retried disable left the entry behind"; return; fi
    ok disable-fs-failure
}

case_enable_fs_failure() {
    local d="$ROOT/enable-fail"
    local rc out st

    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"
    start_daemon "$d" "$NEW" || { bad enable-fs-failure "daemon did not come up"; return; }
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1

    if ! make_unwritable "$d/svc/wf.d"; then
        skip enable-fs-failure "cannot make a directory unwritable here (uid $(id -u))"
        stop_daemon "$d" "$NEW"
        return
    fi
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable foo 2>&1); rc=$?
    restore_writable "$d/svc/wf.d"

    st=1
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1
    for _ in $(seq 1 40); do
        "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && { st=0; break; }
        sleep 0.05
    done

    if [ $rc -eq 0 ]; then bad enable-fs-failure "enable succeeded on an unwritable directory"; stop_daemon "$d" "$NEW"; return; fi
    if [ -e "$d/svc/wf.d/foo" ] || [ -L "$d/svc/wf.d/foo" ]; then
        bad enable-fs-failure "an entry was created although the link could not be"; stop_daemon "$d" "$NEW"; return
    fi
    # Upstream order: the running daemon is told first, so the dependency is in effect for this
    # boot even though the link -- what the *next* boot reads -- could not be written. The note
    # line is the only place that tells the user which half of the change landed.
    if [ $st -ne 0 ]; then
        bad enable-fs-failure "the daemon did not get the dependency although the link failed" \
                <<< "$out"
        stop_daemon "$d" "$NEW"; return
    fi
    case $out in
        *"note: service was enabled for now; persistent enable failed."*) ;;
        *)  bad enable-fs-failure "the note about the persistent half is missing" <<< "$out"
            stop_daemon "$d" "$NEW"; return ;;
    esac

    # With the directory writable again the same command must complete the persistent half.
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable foo 2>&1); rc=$?
    local linked=0
    [ -L "$d/svc/wf.d/foo" ] && linked=1
    stop_daemon "$d" "$NEW"
    if [ $rc -ne 0 ]; then bad enable-fs-failure "retry failed: $out"; return; fi
    if [ $linked -ne 1 ]; then bad enable-fs-failure "retried enable did not create the entry"; return; fi
    ok enable-fs-failure
}


# ---------------------------------------------------------------------------
# 12. online, the daemon's service directory wins over dinitctl's -d
# ---------------------------------------------------------------------------
case_online_uses_daemon_dir() {
    local d="$ROOT/online-dir"
    make_dirs "$d"
    # A decoy tree holding the same descriptions: an implementation that trusts its own -d
    # writes the entry there, where the daemon will never read it.
    mkdir -p "$d/elsewhere/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/elsewhere/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/elsewhere/foo"

    start_daemon "$d" "$NEW" || { bad online-dir "daemon did not come up"; return; }
    "$NEW/dinitctl" -p "$d/sock" start boot > /dev/null 2>&1

    local out rc
    out=$("$NEW/dinitctl" -p "$d/sock" -d "$d/elsewhere" enable foo 2>&1); rc=$?
    if [ $rc -ne 0 ]; then
        bad online-dir "enable exited $rc: $out"; stop_daemon "$d" "$NEW"; return
    fi
    if [ -n "$(ls -A "$d/elsewhere/wf.d")" ]; then
        bad online-dir "the entry went into dinitctl's -d, not the daemon's service directory"
        stop_daemon "$d" "$NEW"; return
    fi
    if [ ! -L "$d/svc/wf.d/foo" ]; then
        bad online-dir "no entry in the daemon's waits-for.d"; stop_daemon "$d" "$NEW"; return
    fi

    # boot is already started, so only the control protocol can make the daemon start foo.
    local st=1
    for _ in $(seq 1 40); do
        "$NEW/dinitctl" -p "$d/sock" is-started foo > /dev/null 2>&1 && { st=0; break; }
        sleep 0.05
    done
    stop_daemon "$d" "$NEW"
    if [ $st -ne 0 ]; then bad online-dir "the daemon never started the enabled dependency"; return; fi
    ok online-dir
}

# ---------------------------------------------------------------------------
# 8. instance names ("svc@arg") over the control protocol
# ---------------------------------------------------------------------------
# The daemon-side name check used to accept only [A-Za-z0-9._-], so every request for an
# instance name was answered with BADREQ and the socket dropped; dinitctl had no BADREQ branch
# and exited 1 silently. `dinitctl start svc@arg` is the documented way to start an instance, so
# this case drives the whole path: start, status, is-started, and an argument that the started
# process actually receives.
case_online_instance_name() {
    local d="$ROOT/inst-name"
    make_dirs "$d"
    # The description writes its argument into a file, so a silent "argument lost" cannot pass.
    printf 'type = process\ncommand = /bin/sh -c "echo $1 > %s/seen.txt; exec /bin/sleep 30"\n' \
        "$d" > "$d/svc/arg"

    start_daemon "$d" "$NEW" || { bad inst-name "daemon did not come up"; return; }

    local out rc
    out=$("$NEW/dinitctl" -p "$d/sock" start arg@hello 2>&1); rc=$?
    if [ $rc -ne 0 ]; then
        bad inst-name "start arg@hello exited $rc: $out"; stop_daemon "$d" "$NEW"; return
    fi

    out=$("$NEW/dinitctl" -p "$d/sock" is-started arg@hello 2>&1); rc=$?
    if [ $rc -ne 0 ] || [ "$out" != "STARTED" ]; then
        bad inst-name "is-started arg@hello = '$out' (rc=$rc)"; stop_daemon "$d" "$NEW"; return
    fi
    out=$("$NEW/dinitctl" -p "$d/sock" status arg@hello 2>&1)
    case $out in
        *"Service: arg@hello"*) ;;
        *) bad inst-name "status arg@hello: $out"; stop_daemon "$d" "$NEW"; return ;;
    esac
    # A different argument is a different instance, not the same record.
    out=$("$NEW/dinitctl" -p "$d/sock" status arg@other 2>&1); rc=$?
    if [ $rc -eq 0 ]; then
        bad inst-name "arg@other was found without being loaded"; stop_daemon "$d" "$NEW"; return
    fi

    # $1 must have been substituted from the instance name, not left empty or literal.
    local seen=""
    for _ in $(seq 1 40); do
        [ -s "$d/seen.txt" ] && { seen=$(cat "$d/seen.txt"); break; }
        sleep 0.05
    done
    stop_daemon "$d" "$NEW"
    if [ "$seen" != "hello" ]; then
        bad inst-name "argument substitution: seen.txt = '$seen' (expected 'hello')"; return
    fi
    ok inst-name
}

# ---------------------------------------------------------------------------
# A description the loader rejects must end dinitctl with an error status, not with a signal:
# enable/disable parse the description in-process, so anything the loader can throw at it (bad
# setting name, unknown type, missing type, unreadable @include) is reached from the command
# line. Upstream had to wrap that path in a try/catch (7306910a); here it is a return code, and
# the property to keep is that a failed parse exits cleanly (rc in 1..127 -- a signal shows up as
# 128+n, and a crash in particular as 139).
# ---------------------------------------------------------------------------
case_loader_error_no_crash() {
    local d="$ROOT/badparse" rc out variant
    for variant in 'type = nonsense' 'frobnicate = 1' '= 1' 'restart = nonsense' '@include missing/inc'; do
        rm -rf "$d"; mkdir -p "$d/svc/wf.d"
        printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
        printf '%s\n' "$variant" > "$d/svc/foo"
        out=$("$NEW/dinitctl" -d "$d/svc" --offline enable foo 2>&1); rc=$?
        if [ $rc -eq 0 ]; then
            bad loader-error-no-crash "'$variant' was accepted: $out"; return
        fi
        if [ $rc -ge 128 ]; then
            bad loader-error-no-crash "'$variant' terminated dinitctl with status $rc: $out"; return
        fi
        if [ -n "$(ls -A "$d/svc/wf.d" 2>/dev/null)" ]; then
            bad loader-error-no-crash "'$variant': a dependency entry was written"; return
        fi
    done
    ok loader-error-no-crash
}

# ---------------------------------------------------------------------------
# waits-for.d comes from the description and may be a variable reference, like any other
# setting. Upstream had to add a pre-load substitution pass for exactly this case (Fixes #555):
# without it "waits-for.d = $WFDIR" was used literally and the link landed in a directory named
# "$WFDIR". This reads the description through the loader, so the value must be substituted.
# ---------------------------------------------------------------------------
case_waits_for_d_var() {
    local d="$ROOT/wfvar" rc
    rm -rf "$d"; mkdir -p "$d/svc/wfvar"
    printf 'type = internal\nwaits-for.d = $WFDIR\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /bin/sleep 30\n' > "$d/svc/foo"

    WFDIR=wfvar "$NEW/dinitctl" -d "$d/svc" --offline enable foo > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then bad waits-for-d-var "enable exited $rc"; return; fi
    if [ ! -L "$d/svc/wfvar/foo" ]; then
        bad waits-for-d-var "no entry in the substituted directory (waits-for.d = \$WFDIR)"; return
    fi
    if [ -e "$d/svc/\$WFDIR" ]; then
        bad waits-for-d-var "the literal '\$WFDIR' was used as a directory name"; return
    fi
    ok waits-for-d-var
}

# ---------------------------------------------------------------------------
# A service that cannot execute is a failed start, and enable has to say so: v7 returns the
# target state with the command reply, and the client then waits for it. Reporting success here
# would make a broken dependency look enabled (the same "sampled too early" failure the v7
# status reply exists to avoid).
# ---------------------------------------------------------------------------
case_online_enable_failed_start() {
    local d="$ROOT/badstart" rc
    rm -rf "$d"; mkdir -p "$d/svc/wf.d"
    printf 'type = internal\nwaits-for.d = wf.d\n' > "$d/svc/boot"
    printf 'type = process\ncommand = /nonexistent-dinit-test-cmd\n' > "$d/svc/miss"
    start_daemon "$d" "$NEW" || { bad enable-failed-start "daemon did not come up"; return; }

    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable miss > /dev/null 2>&1; rc=$?
    stop_daemon "$d" "$NEW"
    if [ $rc -eq 0 ]; then
        bad enable-failed-start "enable of a service that cannot exec exited 0"; return
    fi
    # The file side must still have happened: the enable is not rolled back, it is reported.
    if [ ! -L "$d/svc/wf.d/miss" ]; then
        bad enable-failed-start "the dependency entry was not written"; return
    fi
    ok enable-failed-start
}

# ---------------------------------------------------------------------------
# enable/disable with "svc@arg", both directions. The argument is part of the entry name (it is
# what distinguishes two instances) but never part of the description file name -- getting that
# backwards is what the upstream buffer-overrun fix (f719305) was about. The round trip also
# checks that a plain name does not disturb an argumented entry: "svc1" and "svc1@hello" are
# different dependencies.
# ---------------------------------------------------------------------------
case_service_arg_roundtrip() {
    local d="$ROOT/argrt" rc
    make_dirs "$d"

    "$NEW/dinitctl" -d "$d/svc" --offline enable 'svc1@hello' > /dev/null 2>&1 || {
        bad service-arg-roundtrip "enable svc1@hello failed"; return; }
    "$NEW/dinitctl" -d "$d/svc" --offline disable 'svc1' > /dev/null 2>&1
    if [ ! -L "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg-roundtrip "disabling 'svc1' removed the 'svc1@hello' entry"; return
    fi

    "$NEW/dinitctl" -d "$d/svc" --offline disable 'svc1@hello' > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then bad service-arg-roundtrip "disable svc1@hello exited $rc"; return; fi
    if [ -e "$d/svc/wf.d/svc1@hello" ] || [ -L "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg-roundtrip "the entry survived disable"; return
    fi

    # And enabling it again must work: disable must not have removed the description or left a
    # half-state behind that a second enable trips over.
    "$NEW/dinitctl" -d "$d/svc" --offline enable 'svc1@hello' > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ] || [ ! -L "$d/svc/wf.d/svc1@hello" ]; then
        bad service-arg-roundtrip "re-enable after disable failed (rc=$rc)"; return
    fi
    ok service-arg-roundtrip
}

# ---------------------------------------------------------------------------
# The same round trip online, where the daemon also has to create and drop the live dependency.
# 'is-started svc1@hello' only succeeds if the v7 status reply was read correctly -- the client
# waits for the state it was told about, without a second (racy) query.
# ---------------------------------------------------------------------------
case_online_service_arg() {
    local d="$ROOT/argonline" rc
    make_dirs "$d"
    start_daemon "$d" "$NEW" || { bad online-service-arg "daemon did not come up"; return; }

    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" enable 'svc1@hello' > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then
        bad online-service-arg "online enable svc1@hello exited $rc"; stop_daemon "$d" "$NEW"; return
    fi
    if [ ! -L "$d/svc/wf.d/svc1@hello" ]; then
        bad online-service-arg "no dependency entry"; stop_daemon "$d" "$NEW"; return
    fi
    "$NEW/dinitctl" -p "$d/sock" is-started 'svc1@hello' > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then
        bad online-service-arg "the enabled instance is not running"; stop_daemon "$d" "$NEW"; return
    fi

    "$NEW/dinitctl" -p "$d/sock" -d "$d/svc" disable 'svc1@hello' > /dev/null 2>&1; rc=$?
    if [ $rc -ne 0 ]; then
        bad online-service-arg "online disable svc1@hello exited $rc"; stop_daemon "$d" "$NEW"; return
    fi
    if [ -L "$d/svc/wf.d/svc1@hello" ]; then
        bad online-service-arg "the dependency entry survived disable"; stop_daemon "$d" "$NEW"; return
    fi
    "$NEW/dinitctl" -p "$d/sock" is-started 'svc1@hello' > /dev/null 2>&1 && {
        bad online-service-arg "the instance is still running after disable"
        stop_daemon "$d" "$NEW"; return
    }
    stop_daemon "$d" "$NEW"
    ok online-service-arg
}

case_ref_parity() {
    [ -n "$REF" ] || return 0
    local d="$ROOT/parity"
    local impl bindir rc_ref rc_new

    parity_one() {
        local label=$1; shift
        local out_ref out_new
        make_dirs "$ROOT/par-$label"
        out_ref=$("$REF/dinitctl" -d "$ROOT/par-$label/svc" "$@" 2>&1); rc_ref=$?
        make_dirs "$ROOT/par-$label"
        out_new=$("$NEW/dinitctl" -d "$ROOT/par-$label/svc" "$@" 2>&1); rc_new=$?
        if [ $rc_ref -ne $rc_new ]; then
            bad "parity-$label" "exit status ref=$rc_ref new=$rc_new"
            return 1
        fi
        return 0
    }

    parity_one enable --offline enable foo || return
    parity_one arg --offline enable 'svc1@hello' || return
    parity_one again --offline disable foo || return
    ok parity
}

case_online_propagates
case_offline_does_not_propagate
case_absolute_waits_for_d
case_disable
case_service_arg
case_refusals
case_loader_parse
case_online_env_expand
case_disable_stop_semantics
case_disable_stop_semantics 6   # pre-v7 path: legacy command + separate status query
case_disable_reports_not_stopping
case_disable_fs_failure
case_enable_fs_failure
case_output_wording
case_online_uses_daemon_dir
case_online_instance_name
case_loader_error_no_crash
case_waits_for_d_var
case_online_enable_failed_start
case_service_arg_roundtrip
case_online_service_arg
case_ref_parity

echo "----"
echo "passed: $pass  failed: $fail${skipped:+  skipped: $skipped}"
[ -n "$failed_cases" ] && echo "failed cases:$failed_cases"
[ "$fail" -eq 0 ]
