#!/bin/sh
# analyzer-clang-check.sh -- fail if scan-build reports anything outside the clang baseline.
#
# The GCC side is handled by analyzer-check.sh (-Danalyzer=true + baseline). clang runs a
# different set of checkers, so it needs its own gate; this script only compares, it does not
# build. Produce the log with something like:
#
#   scan-build -o scan-reports ninja -C build-clang-c2y 2>&1 | tee clang-analyzer.log
#   tests/analyzer-clang-check.sh clang-analyzer.log
#
# Usage: tests/analyzer-clang-check.sh <log-file>
# Exit: 0 clean, 1 new/excess diagnostics, 2 usage problem.
set -u

if [ $# -ne 1 ]; then
    echo "usage: $0 <scan-build-log>" >&2
    exit 2
fi
log=$1
[ -f "$log" ] || { echo "no such log: $log" >&2; exit 2; }

heredir=$(cd "$(dirname "$0")" && pwd)
baseline=$heredir/analyzer-clang-baseline.txt
[ -f "$baseline" ] || { echo "missing $baseline" >&2; exit 2; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# "<path>/src/env/dinit-env.c:144:25: warning: ... [unix.Malloc]" -> "dinit-env.c unix.Malloc"
# Only checker tags of the form "package.Checker" are taken; compiler warnings such as
# [-Wunused-variable] are not clang analyser diagnostics and are ignored here.
sed -n -E 's#^[^:]*/([^/]+):[0-9]+:[0-9]+: (warning|error): .*\[([a-z]+\.[A-Za-z]+)\].*#\1 \3#p' "$log" \
    | sort | uniq -c | awk '{print $2" "$3" "$1}' | sort > "$work/current"

# Baseline: "file checker count"
sed -e 's/#.*//' "$baseline" | awk 'NF>=3 {print $1" "$2" "$3}' | sort > "$work/baseline"

fail=0
while read -r file checker count; do
    allowed=$(awk -v f="$file" -v c="$checker" '$1==f && $2==c {print $3}' "$work/baseline")
    [ -n "$allowed" ] || allowed=0
    if [ "$count" -gt "$allowed" ]; then
        printf 'FAIL: %s [%s] reported %s time(s), baseline allows %s\n' "$file" "$checker" "$count" "$allowed"
        fail=1
    fi
done < "$work/current"

# Baseline entries that are gone: report, do not fail (the diagnostic may be fixed) -- but a
# shrink should be made permanent by editing the baseline.
while read -r file checker count; do
    now=$(awk -v f="$file" -v c="$checker" '$1==f && $2==c {print $3}' "$work/current")
    [ -n "$now" ] || now=0
    if [ "$now" -lt "$count" ]; then
        printf 'note: %s [%s] now %s, baseline says %s -- lower the baseline\n' "$file" "$checker" "$now" "$count"
    fi
done < "$work/baseline"

if [ $fail -ne 0 ]; then
    printf 'See CONVERSION-REPORT.md item 178 before adding anything to tests/analyzer-clang-baseline.txt.\n'
    exit 1
fi

echo "clang analyzer: no new diagnostics ($(wc -l < "$work/current" | tr -d ' ') reported)"
exit 0
