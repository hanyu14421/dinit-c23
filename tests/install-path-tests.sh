#!/bin/bash
# The daemon fixes the absolute paths it will exec at build time: `dinit` for a soft reboot and
# `<sbindir>/shutdown` for a shutdown request. Both come from Meson's install layout now. This
# checks the built binary against that layout, which is the part that can be checked without
# rebooting a machine; whether the re-exec itself works is covered by the QEMU suite.
#
# Regression this exists for: BINDIR/SBINDIR used to be left at mconfig.h's defaults
# ('/usr/bin', '/usr/sbin'), while `meson install` put dinit in '<prefix>/bin' - a default
# prefix of /usr/local then meant the soft reboot looked for /usr/bin/dinit and failed.

set -u

: "${DINIT_BIN:?DINIT_BIN must point at the built dinit binary}"
: "${EXPECTED_BINDIR:?EXPECTED_BINDIR must be the configured bindir}"
: "${EXPECTED_SBINDIR:?EXPECTED_SBINDIR must be the configured sbindir}"

fail=0

# Both paths are stored as the directory only ("%s/dinit", "%s/%sshutdown"), so compare whole
# strings rather than looking for a concatenated path.
dirs=$(strings -a "$DINIT_BIN")

check_present() {
    local want="$1"
    if ! printf '%s\n' "$dirs" | grep -qxF -- "$want"; then
        echo "FAIL: '$want' is not in $DINIT_BIN"
        fail=1
    fi
}

check_absent() {
    local unwanted="$1"
    if printf '%s\n' "$dirs" | grep -qxF -- "$unwanted"; then
        echo "FAIL: stale path '$unwanted' is still in $DINIT_BIN"
        fail=1
    fi
}

check_present "$EXPECTED_BINDIR"
check_present "$EXPECTED_SBINDIR"

# The mconfig.h defaults must not survive when the configured layout differs from them.
if [ "$EXPECTED_BINDIR" != "/usr/bin" ]; then
    check_absent "/usr/bin"
fi
if [ "$EXPECTED_SBINDIR" != "/usr/sbin" ]; then
    check_absent "/usr/sbin"
fi

if [ $fail -ne 0 ]; then
    echo "dinit was built for bindir=$EXPECTED_BINDIR sbindir=$EXPECTED_SBINDIR"
    exit 1
fi

echo "PASS: soft reboot looks for $EXPECTED_BINDIR/dinit, shutdown for $EXPECTED_SBINDIR/shutdown"
exit 0
