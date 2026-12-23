#!/bin/bash
# PID 1 behaviour tests, run on a real kernel in QEMU.
#
# A static busybox initramfs boots the binary under test as the actual PID 1 (rdinit),
# so this covers what the namespace-based pid1-tests.sh cannot: the real /dev/console
# grab, the real reboot()/poweroff()/halt() system calls, real utmp writes and the
# real /sbin/shutdown exec.
#
# Each case supplies a driver script (a `scripted` service that runs the checks) and
# optionally its own `boot` service definition.  Both implementations are booted with
# the same initramfs layout and their serial transcripts are diffed after
# normalisation.
#
#   usage: qemu-pid1-tests.sh [-v] [case ...]
#
# The QEMU sysroot is created by tests/qemu/setup-qemu.sh.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
NEW=${DINIT_NEW:-$HERE/../meson-musl}
REF=${DINIT_REF:-}
if [ -z "$REF" ] || [ ! -x "$REF/dinit" ]; then
    echo "[SKIP] DINIT_REF is not set or has no dinit binary: this suite diffs against the reference" >&2
    exit 77
fi
QEMU_DIR=${QEMU_DIR:-/home/user/dinit-qemu}
mkdir -p "$HERE/.qemu-work"
WORK=$(mktemp -d "$HERE/.qemu-work/run.XXXXXX")
VERBOSE=0

# The musl build is static; a glibc (or glibc+capabilities) build needs the dynamic runtime.
# Decided by inspecting the binary rather than the directory name, so any build directory
# works (meson-cap is glibc-linked too).
if ldd "$NEW/dinit" 2>&1 | grep -q '=>'; then
    NEW_VARIANT=dynamic
else
    NEW_VARIANT=static
fi

while [ $# -gt 0 ]; do
    case "$1" in
        -v) VERBOSE=1 ;;
        *) break ;;
    esac
    shift
done

if [ ! -x "$QEMU_DIR/sysroot/usr/bin/qemu-system-x86_64" ]; then
    echo "qemu missing; run tests/qemu/setup-qemu.sh first" >&2
    exit 77
fi

PASS=0
FAIL=0
FAILED=()

# strip everything that legitimately differs between two boots
#   `reboot: <errno>` - the message after a failed reboot() prints strerror(errno), and that
#   errno is whatever the last failing syscall left behind (umount, mkdir, ...). The two
#   implementations take slightly different routes through the pre-reboot cleanup, so the
#   text is not part of the contract; the surrounding kexec diagnostics are compared normally.
normalise() {
    sed -e 's/\x1b\[[0-9;?]*[a-zA-Z]//g' -e 's/\x1b[()][0-9A-B]//g' \
        -e 's/\r$//' \
        | grep -v '^\[ *[0-9]*\.[0-9]*\] ' \
        | grep -v '^qemu-system-x86_64: terminating on signal' \
        | grep -v '^SeaBIOS (version' \
        | grep -v '^Booting from ROM' \
        | sed -e 's/(pid: [0-9]*)/(pid: N)/g' \
              -e 's/Process ID: [0-9]*/Process ID: N/g' \
              -e 's/\bpid [0-9][0-9]*\b/pid N/g' \
              -e 's/[A-Z][a-z][a-z] [ 0-9][0-9] [0-9][0-9]:[0-9][0-9]/DATE TIME/' \
              -e 's/^reboot: .*/reboot: ERRNO/' \
              -e 's/^PROC: [0-9][0-9]*/PROC: PID/'
}

# write a driver script with the standard console redirection prologue
mkdriver() {
    local case_dir=$1 out=$2
    {
        echo '#!/bin/sh'
        # dinit gives service processes /dev/null on stdout; the transcript we diff
        # lives on the console, so point everything there explicitly.
        echo 'exec >/dev/console 2>&1'
        echo 'ctl() { "$@" 2>&1 | sed "s/^/CTL: /"; }'
        cat "$case_dir/driver.sh"
    } > "$out"
    chmod +x "$out"
}

run_case() {
    local name=$1
    local case_dir=$HERE/qemu/cases/$name
    local new_log=$WORK/$name.new
    local ref_log=$WORK/$name.ref
    local cpio=$WORK/$name.cpio
    local input=""
    local timeout_s=25
    # Kernel cmdline words that are not consumed by the kernel are handed to /init,
    # which passes them on to dinit.  A case that drives hundreds of start/stop
    # cycles leaves a `dinit-args` file (e.g. "--quiet") so the console transcript
    # stays readable.
    local case_args=""
    if [ -f "$case_dir/dinit-args" ]; then case_args=$(cat "$case_dir/dinit-args"); fi

    # A case may need a different reference build (the capabilities case needs the
    # libcap-enabled reference, which is a separate configure/make tree).
    local case_ref=$REF
    if [ -f "$case_dir/ref_bindir" ]; then
        case_ref=$(cat "$case_dir/ref_bindir")
    fi
    # The per-case hint file records an absolute path on whichever machine the case was
    # authored on. If it does not exist here, say which case is being skipped and why instead
    # of running QEMU twice and diffing against nothing.
    if [ ! -x "$case_ref/dinit" ]; then
        echo "SKIP $name (reference build not available: $case_ref)"
        return
    fi

    if [ -f "$case_dir/cap-only" ]; then
        if ! ldd "$NEW/dinit" 2>/dev/null | grep -q libcap; then
            echo "SKIP $name (needs a build with -Dcapabilities=enabled)"
            return
        fi
        # The comparison side needs a libcap-enabled reference too; that is normally a separate
        # configure/make tree, so it is named by DINIT_REF_CAP rather than by a recorded
        # absolute path (which only exists on the machine the case was authored on).
        if [ -n "${DINIT_REF_CAP:-}" ]; then
            case_ref=$DINIT_REF_CAP
        fi
        if ! ldd "$case_ref/dinit" 2>/dev/null | grep -q libcap; then
            echo "SKIP $name (reference is not libcap-enabled: set DINIT_REF_CAP)"
            return
        fi
    fi

    if [ -f "$case_dir/glibc-only" ] && [ "$NEW_VARIANT" != dynamic ]; then
        echo "SKIP $name (needs a glibc build: musl has no utmpx)"
        return
    fi

    if [ -f "$case_dir/input" ]; then
        timeout_s=20
        input=$case_dir/input
    fi
    if [ -f "$case_dir/timeout" ]; then
        timeout_s=$(cat "$case_dir/timeout")
    fi

    # build one initramfs per side; the driver script differs only in nothing, so
    # both sides get byte-identical userland except the dinit binary itself.
    expose_boot() {
        if [ -f "$case_dir/boot" ]; then export BOOT_FILE=$case_dir/boot; else unset BOOT_FILE; fi
        if [ -d "$case_dir/services" ]; then export SERVICES_DIR=$case_dir/services; else unset SERVICES_DIR; fi
        export DRIVER_FILE=$WORK/$name.driver
    }

    mkdriver "$case_dir" "$WORK/$name.driver"
    expose_boot
    bash "$HERE/qemu/build-initramfs.sh" "$NEW" "$cpio" "$NEW_VARIANT" >/dev/null || {
        echo "FAIL $name (initramfs/new)"; FAIL=$((FAIL+1)); FAILED+=("$name"); return; }

    if [ -f "$input" ]; then
        # feed the console keystrokes after the boot attempt has settled
        ( while read -r delay keys; do sleep "$delay"; printf '%b\n' "$keys"; done < "$input" ) \
            | timeout "$timeout_s" bash "$HERE/qemu/run-qemu.sh" "$cpio" "$timeout_s" "$case_args" \
            > "$WORK/$name.new.raw" 2>&1
        normalise < "$WORK/$name.new.raw" > "$new_log"
    else
        timeout "$timeout_s" bash "$HERE/qemu/run-qemu.sh" "$cpio" "$timeout_s" "$case_args" < /dev/null \
            > "$WORK/$name.new.raw" 2>&1
        normalise < "$WORK/$name.new.raw" > "$new_log"
    fi

    bash "$HERE/qemu/build-initramfs.sh" "$case_ref" "$cpio" dynamic >/dev/null || {
        echo "FAIL $name (initramfs/ref)"; FAIL=$((FAIL+1)); FAILED+=("$name"); return; }

    if [ -f "$input" ]; then
        ( while read -r delay keys; do sleep "$delay"; printf '%b\n' "$keys"; done < "$input" ) \
            | timeout "$timeout_s" bash "$HERE/qemu/run-qemu.sh" "$cpio" "$timeout_s" "$case_args" \
            > "$WORK/$name.ref.raw" 2>&1
        normalise < "$WORK/$name.ref.raw" > "$ref_log"
    else
        timeout "$timeout_s" bash "$HERE/qemu/run-qemu.sh" "$cpio" "$timeout_s" "$case_args" < /dev/null \
            > "$WORK/$name.ref.raw" 2>&1
        normalise < "$WORK/$name.ref.raw" > "$ref_log"
    fi

    # A case that must reach a shutdown path is marked with `expect-exit`: the VM has to
    # terminate on its own (reboot/poweroff), not sit until the timeout fires.
    if [ -f "$case_dir/expect-exit" ]; then
        for side in new ref; do
            if grep -q 'terminating on signal 15' "$WORK/$name.$side.raw"; then
                echo "FAIL $name ($side never shut down: input not delivered?)"
                FAIL=$((FAIL+1)); FAILED+=("$name"); return
            fi
        done
    fi

    # dinit and dinitctl are two processes writing to the same tty, so the interleaving of
    # dinit's own state lines with dinitctl's output is pure timing.  Everything dinitctl
    # printed is prefixed with "CTL: " by the driver and compared as a sorted block, the
    # rest of the transcript is compared in order.
    split_ctl() {
        local f=$1
        grep '^CTL: ' "$f" | sort > "$f.ctl"
        grep -v '^CTL: ' "$f" > "$f.body"
        {
            cat "$f.body"
            echo "--- dinitctl output (order-insensitive) ---"
            cat "$f.ctl"
        } > "$f.norm"
    }
    split_ctl "$new_log"
    split_ctl "$ref_log"
    new_log="$new_log.norm"
    ref_log="$ref_log.norm"

    if diff -u "$ref_log" "$new_log" > "$WORK/$name.diff"; then
        PASS=$((PASS+1))
        echo "PASS $name"
        [ "$VERBOSE" = 1 ] && cat "$new_log"
    else
        FAIL=$((FAIL+1))
        FAILED+=("$name")
        echo "FAIL $name"
        cat "$WORK/$name.diff"
    fi
}

if [ $# -gt 0 ]; then
    CASES=("$@")
else
    CASES=()
    for d in "$HERE"/qemu/cases/*/; do
        CASES+=("$(basename "$d")")
    done
fi

for c in "${CASES[@]}"; do
    run_case "$c"
done

echo "-----"
echo "qemu pid1: $PASS passed, $FAIL failed"
if [ "$FAIL" -ne 0 ]; then
    echo "work dir kept: $WORK"
    exit 1
fi
rm -rf "$WORK"