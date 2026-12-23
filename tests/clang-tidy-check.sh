#!/usr/bin/env bash
# Gate clang-tidy output against tests/clang-tidy-baseline.txt.
#
# Usage: tests/clang-tidy-check.sh <clang-tidy.log>
#
# Exit status is 0 when every diagnostic in the log is covered by the baseline, 1 when a
# diagnostic appears that the baseline does not account for. Diagnostics disappearing is
# reported as a note, not a failure -- that is how the baseline is supposed to shrink --
# but the note names the stale entry so it gets removed in the same change.
#
# Matching is by (path, checker) with a count, not by line number: line numbers move for
# reasons that have nothing to do with the diagnostic, and a baseline that breaks on every
# unrelated edit teaches people to bypass the gate.
set -u

log=${1:?usage: $0 <clang-tidy.log>}
here=$(cd "$(dirname "$0")" && pwd)
base=$here/clang-tidy-baseline.txt

if [ ! -f "$log" ]; then
    echo "clang-tidy-check: no log at $log" >&2
    exit 2
fi
if [ ! -f "$base" ]; then
    echo "clang-tidy-check: no baseline at $base" >&2
    exit 2
fi

awk -v basefile="$base" '
    # Paths arrive as either an absolute build path or ../-relative to the build dir.
    function norm(p) {
        sub(/^.*\/dinit-c23\/dinit-c23\//, "", p)
        sub(/^\.\.\//, "", p)
        return p
    }
    /:[0-9]+:[0-9]+: (warning|error): / {
        split($0, parts, ":")
        path = norm(parts[1])
        if (match($0, /\[[A-Za-z0-9._,-]+\][ \t]*$/)) {
            chk = substr($0, RSTART + 1, RLENGTH - 2)
            sub(/[ \t]+$/, "", chk)
            got[path " " chk]++
        }
    }
    END {
        while ((getline line < basefile) > 0) {
            if (line ~ /^[ \t]*#/ || line ~ /^[ \t]*$/) continue
            split(line, f, " ")
            base[f[1] " " f[2]] = f[3] + 0
        }
        bad = 0
        for (k in got) {
            if (got[k] > base[k]) {
                printf "NEW: %s -- %d diagnostic(s), baseline allows %d\n", k, got[k], base[k]
                bad = 1
            }
        }
        for (k in base) {
            if (base[k] > got[k]) {
                printf "STALE: %s -- baseline says %d, log has %d (shrink the baseline)\n", k, base[k], got[k]
            }
        }
        if (bad) {
            print "clang-tidy-check: FAIL (new diagnostics above)"
            exit 1
        }
        print "clang-tidy-check: OK (no diagnostic outside the baseline)"
        exit 0
    }
' "$log"
