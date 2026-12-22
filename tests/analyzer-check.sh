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
# takes minutes, not seconds.
find "$srcdir/src" "$srcdir/tests" -name '*.c' -exec touch {} + 2>/dev/null || true

# -Werror makes ninja stop at the first failing object; the warnings we care about are all
# already in the log by then, so a non-zero exit from ninja is not an error for this script.
ninja -C "$builddir" >"$log" 2>&1 || true

# "…/src/core/control.c:862:19: warning: … [-Wanalyzer-null-dereference]" -> "control.c -Wanalyzer-null-dereference"
current=$builddir/analyzer-current.txt
sed -n -E 's#^[^:]*/([^/]+):[0-9]+:[0-9]+: (warning|error): .*\[(-Wanalyzer-[a-z-]+)\].*#\1 \3#p' "$log" \
    | sort -u > "$current"

# The baseline is written for humans (comments, aligned columns); comm wants one sorted
# "file category" token pair per line.
baseline_norm=$builddir/analyzer-baseline.sorted
sed -e 's/#.*//' -e 's/[[:space:]][[:space:]]*/ /g' -e 's/^ //' -e 's/ $//' "$baseline" \
    | grep -v '^$' | sort -u > "$baseline_norm"

new=$(comm -23 "$current" "$baseline_norm")
gone=$(comm -13 "$current" "$baseline_norm")

if [ -n "$gone" ]; then
    printf 'note: baseline lines currently not reported -- fixed, or this gcc has no such check:\n'
    printf '%s\n' "$gone" | sed 's/^/    /'
fi

if [ -n "$new" ]; then
    printf 'FAIL: analyser reported diagnostics that are not in the baseline:\n'
    printf '%s\n' "$new" | sed 's/^/    /'
    printf 'See CONVERSION-REPORT.md item 176 before adding any of them to the baseline.\n'
    exit 1
fi

echo "analyzer: no new diagnostics ($(wc -l < "$current" | tr -d ' ') baselined)"
exit 0
