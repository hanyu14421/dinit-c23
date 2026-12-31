#!/bin/sh
# analyzer-check.sh -- fail if GCC's static analyser reports anything new.
#
# Why this exists: -Danalyzer=true deliberately downgrades a few analyser categories to
# warnings so that -Dwerror=true does not turn "the analyser gave up" or a known false
# positive into a build failure. The side effect of a per-category -Wno-error is that a real
# bug in the same category would also only be a warning. This script closes that hole the
# other way round: it diffs the analyser's output against tests/analyzer-baseline.txt and
# fails on any (file, category) pair that is not in the baseline.
#
# It counts, it does not just dedupe. A set of (file, category) pairs cannot see a *second*
# finding in a pair that is already baselined - and the broad pairs in the baseline are
# exactly the ones a regression is likely to land in (dinit.c fd-leak, proc-service.c
# fd-leak, load-service.c malloc-leak). So each baseline line may carry the number of
# diagnostics that were accepted for it:
#
#     load-service.c     -Wanalyzer-malloc-leak 2
#
# A line without a number means 1. More than the number is a failure; fewer is a note (a
# diagnostic that got fixed, or a gcc that does not have that check). Raise a number only
# after the reason for the extra diagnostic is written down.
#
# Usage:
#   meson setup banalyzer . -Danalyzer=true -Dwerror=true
#   tests/analyzer-check.sh banalyzer
#
# Leaves the full log in <build-dir>/analyzer.log. Exit codes: 0 clean, 1 new diagnostics,
# 2 usage/setup problem.
set -u

if [ $# -ne 1 ]; then
    echo "usage: $0 <build-dir configured with -Danalyzer=true>" >&2
    exit 2
fi

builddir=$1
srcdir=$(cd "$(dirname "$0")/.." && pwd)
baseline=$srcdir/tests/analyzer-baseline.txt
log=$builddir/analyzer.log

if [ ! -f "$builddir/build.ninja" ]; then
    echo "$builddir is not a Meson build directory" >&2
    exit 2
fi
if [ ! -f "$baseline" ]; then
    echo "missing $baseline" >&2
    exit 2
fi

# The analyser only runs when a translation unit is actually recompiled, so touch them all.
# This is why the script is manual and never part of `meson test`: a full -fanalyzer pass
# takes minutes, not seconds. tests/analyzer-gate-tests.sh sets ANALYZER_CHECK_TOUCH=0: it
# exercises this script's comparison against a synthetic log, and it must not dirty every
# source file (and force a rebuild of everything) to do that.
if [ "${ANALYZER_CHECK_TOUCH:-1}" = 1 ]; then
    find "$srcdir/src" "$srcdir/tests" -name '*.c' -exec touch {} + 2>/dev/null || true
fi

# -Werror makes ninja stop at the first failing object; the warnings we care about are all
# already in the log by then, so a non-zero exit from ninja is not an error for this script.
ninja -C "$builddir" >"$log" 2>&1 || true

# "…/src/core/control.c:862:19: warning: … [-Wanalyzer-null-dereference]" -> "control.c -Wanalyzer-null-dereference"
# then counted: "control.c -Wanalyzer-null-dereference 2".
current=$builddir/analyzer-current.txt
sed -n -E 's#^[^:]*/([^/]+):[0-9]+:[0-9]+: (warning|error): .*\[(-Wanalyzer-[a-z-]+)\].*#\1 \3#p' "$log" \
    | sort | uniq -c \
    | awk '{ print $2 " " $3 " " $1 }' \
    | sort -k1,1 -k2,2 > "$current"

# The baseline is written for humans (comments, aligned columns, optional counts); reduce it
# to the same "file category count" triple.
baseline_norm=$builddir/analyzer-baseline.norm
sed -e 's/#.*//' -e 's/[[:space:]][[:space:]]*/ /g' -e 's/^ //' -e 's/ $//' "$baseline" \
    | grep -v '^$' \
    | awk 'NF >= 2 { c = (NF >= 3 && $3 ~ /^[0-9]+$/) ? $3 + 0 : 1; print $1 " " $2 " " c }' \
    | sort -k1,1 -k2,2 -u > "$baseline_norm"

report=$builddir/analyzer-diff.txt
awk '
    FNR == NR {
        key = $1 " " $2;
        base[key] = $3;
        if (!(key in known)) { known[key] = 1; order[++n] = key }
        next
    }
    {
        key = $1 " " $2;
        seen[key] = 1;
        if (!(key in base)) {
            printf "new:   %s (not in the baseline)\n", key;
            bad = 1;
        }
        else if ($3 + 0 > base[key] + 0) {
            printf "extra: %s (baseline %d, now %d)\n", key, base[key], $3;
            bad = 1;
        }
        else if ($3 + 0 < base[key] + 0) {
            printf "note:  %s (baseline %d, now %d)\n", key, base[key], $3;
        }
    }
    END {
        for (i = 1; i <= n; i++) {
            if (!(order[i] in seen)) printf "note:  %s not reported at all\n", order[i];
        }
        exit bad
    }
' "$baseline_norm" "$current" > "$report"
status=$?

if [ "$status" -ne 0 ]; then
    printf 'FAIL: analyser reported diagnostics beyond what the baseline accepts:\n'
    grep -E '^(new|extra): ' "$report" | sed 's/^/    /'
    if grep -q '^note: ' "$report"; then
        printf 'Notes:\n'
        grep '^note: ' "$report" | sed 's/^/    /'
    fi
    printf 'See CONVERSION-REPORT.md item 176 before raising a baseline count.\n'
    exit 1
fi

printf 'analyzer: no new diagnostics (%s file/category pairs, %s diagnostics)\n' \
    "$(wc -l < "$current" | tr -d ' ')" "$(awk '{s += $3} END {print s + 0}' "$current")"
if grep -q '^note: ' "$report"; then
    printf 'analyzer: baseline entries no longer reported (listed in %s):\n' "$report"
    grep '^note: ' "$report" | sed 's/^/    /'
fi
exit 0
