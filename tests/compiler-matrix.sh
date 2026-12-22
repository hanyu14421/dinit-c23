#!/usr/bin/env bash
# compiler-matrix.sh -- build the whole tree with every compiler/standard pair this project
# claims to support, and gate the static analyser on its baseline.
#
# Why it is in the repo: the matrix used to live in a one-off shell snippet on the machine with
# several compilers installed, and its analyser step only wrote a log -- nobody diffed it, so a
# new diagnostic went unnoticed unless a human read the log. Here the analyser step ends in
# tests/analyzer-check.sh, which fails on anything outside tests/analyzer-baseline.txt.
#
# Requirements: gcc >= 14 (for -std=c23/-std=c2y) and clang >= 18. A machine with an older gcc
# (e.g. gcc 11) cannot run the c23/c2y rows at all; run the single-compiler builds by hand
# there instead.
#
# Usage:
#   tests/compiler-matrix.sh                 # build every row
#   tests/compiler-matrix.sh --with-tests    # ... and run `meson test` for each row
#   JOBS=8 tests/compiler-matrix.sh
#
# Every row uses its own build dir (build-<name>), so a failure in one row does not stop the
# others from being reported; the exit status is non-zero if any row failed.
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

JOBS="${JOBS:-$(nproc)}"
WITH_TESTS=0
[[ "${1:-}" == "--with-tests" ]] && WITH_TESTS=1

failed=()
passed=()

# run_build <name> <cc> <std> [extra meson args...]
run_build() {
    local name="$1" cc="$2" standard="$3"
    shift 3
    local builddir="build-${name}"

    echo
    echo "========================================"
    echo "Compiler : $cc"
    echo "Standard : $standard"
    echo "Build dir: $builddir"
    echo "========================================"

    # The compiler is fixed by the first setup and stored in the build dir; the reconfigure
    # branch cannot change it. That is why the directory name carries the compiler: a row that
    # swaps compilers must get a fresh directory, not a reconfigure.
    # Explicit `|| return 1` on every step: set -e does not abort a function called from an
    # `if` condition, so without these a failed ninja would fall through to the next step and
    # the row could still be reported as passed.
    if [[ -d "$builddir" ]]; then
        meson setup --reconfigure "$builddir" \
            -Dc_std="$standard" -Dwerror=true -Dbuildtype=debug "$@" || return 1
    else
        CC="$cc" meson setup "$builddir" \
            -Dc_std="$standard" -Dwerror=true -Dbuildtype=debug "$@" || return 1
    fi

    ninja -C "$builddir" -j "$JOBS" || return 1

    if (( WITH_TESTS )); then
        # -j 4 or lower: the console-/monitor-/env-file-/dinitctl-enable- scripts share
        # tests/*-out, so they cannot run in parallel with themselves.
        meson test -C "$builddir" --no-suite long -j 4 || return 1
    fi
    return 0
}

# run_analyzer: -Danalyzer=true only keeps known false positives from breaking the build (a
# per-category -Wno-error). The actual gate is analyzer-check.sh, which owns the whole build:
# the analyser only runs on translation units that are actually recompiled, so it has to touch
# them and rebuild. Do not run ninja here first -- that would compile everything twice.
run_analyzer() {
    local builddir="build-gcc-c2y-analyzer"

    echo
    echo "========================================"
    echo "GCC C2y static analysis (gated by tests/analyzer-check.sh)"
    echo "========================================"

    if [[ -d "$builddir" ]]; then
        meson setup --reconfigure "$builddir" \
            -Dc_std=c2y -Dwerror=false -Dbuildtype=debug -Danalyzer=true
    else
        CC=gcc meson setup "$builddir" \
            -Dc_std=c2y -Dwerror=false -Dbuildtype=debug -Danalyzer=true
    fi

    tests/analyzer-check.sh "$builddir"
}

run_row() {
    local label="$1"; shift
    if "$@"; then
        passed+=("$label")
    else
        failed+=("$label")
        echo "!!! row failed: $label" >&2
    fi
}

echo "Starting dinit-c23 compiler matrix (jobs=$JOBS, tests=$WITH_TESTS)"

run_row "gcc-c23"   run_build gcc-c23   gcc   c23
run_row "gcc-c2y"   run_build gcc-c2y   gcc   c2y
run_row "clang-c23" run_build clang-c23 clang c23
run_row "clang-c2y" run_build clang-c2y clang c2y
run_row "analyzer"  run_analyzer

echo
echo "========================================"
printf 'passed: %s\n' "${passed[*]:-none}"
if (( ${#failed[@]} )); then
    printf 'FAILED: %s\n' "${failed[*]}"
    echo "========================================"
    exit 1
fi
echo "ALL BUILDS COMPLETED SUCCESSFULLY"
echo "========================================"
