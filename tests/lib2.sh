#!/bin/bash
# Extended comparison harness: supports raw shell commands (lines starting with '!').
ROOT=${ROOT:-$(dirname "$0")/run2}
REF=${DINIT_REF:-}
NEW=${DINIT_NEW:-$(dirname "$0")/../build/glibc}

# A comparison needs a reference implementation. The default used to be a hard-coded path in
# the developer's own tree, so every case failed with "[ref] daemon did not come up" on any
# other machine instead of saying what was missing. meson passes -Dreference_bindir here.
if [ -z "$REF" ] || [ ! -x "$REF/dinit" ]; then
    echo "SKIP: no reference dinit; set DINIT_REF to an upstream build directory (got '${REF:-<unset>}')" >&2
    exit 77
fi


norm() {
    sed -E -e 's/0x[0-9a-f]+/0xADDR/g' \
           -e 's/\[ ?[0-9]+ ?[0-9]+ ?\]/[ PID ]/g' \
           -e 's/(Process ID|pid|PID)[ :=]*[0-9]+/\1 N/g' \
           -e 's/[0-9]{4}-[0-9]{2}-[0-9]{2}[ T][0-9:.]+//g' \
           -e 's/[0-9]+(\.[0-9]+)? ?(ms|s|sec|us)\b/N\1/g' \
           -e 's/pipe:[0-9]+/pipe:N/g'
}

case_dir() { echo "$ROOT/$1"; }

# run2 <name> <dir> "<cmd1;cmd2;...>"
#   ('!' prefix => raw shell, $BINDIR expanded; a bare dinitctl subcommand cannot run shell
#   builtins, so any delay inside a case must be written as "!sleep N" — plain "sleep N" is
#   sent to dinitctl and errors out, which silently turns a timed case into an untimed one)
run2() {
    local name=$1 dir=$2 cmds=$3
    mkdir -p "$dir"
    [ -f "$dir/svc/boot" ] || printf 'type = internal\n' > "$dir/svc/boot"
    local out="$ROOT/$name"
    : > "$out-ref.out"; : > "$out-new.out"
    local pre_files=" $(ls -A "$dir" | tr '\n' ' ')"
    for impl in ref new; do
        local bindir sock log dpid
        if [ $impl = ref ]; then bindir=$REF; else bindir=$NEW; fi
        sock="$dir-$impl.sock"; log="$out-$impl.log"
        rm -f "$sock"
        # Both implementations share the service directory (descriptions are written with
        # absolute paths into it), so files a service produced during the first run are still
        # there for the second: order.txt, app.log, pid files. Delete whatever appeared since the
        # case created its fixtures -- but not the fixtures themselves (env files live here too).
        for e in "$dir"/* "$dir"/.[!.]*; do
            [ -e "$e" ] || continue
            case " $pre_files " in *" $(basename "$e") "*) ;; *) rm -rf "$e";; esac
        done
        setsid "$bindir/dinit" -d "$dir/svc" -p "$sock" -u --quiet > "$log" 2>&1 < /dev/null &
        dpid=$!
        for i in $(seq 1 40); do [ -S "$sock" ] && break; sleep 0.05; done
        printf '### commands\n' >> "$out-$impl.out"
        local IFS=';'
        for c in $cmds; do
            c="$(echo "$c" | sed -e 's/^ *//' -e 's/ *$//')"
            [ -z "$c" ] && continue
            printf -- '--- %s\n' "$c" >> "$out-$impl.out"
            if [ "${c:0:1}" = '!' ]; then
                local raw=${c:1} script="$ROOT/$name-$impl.sh"
                printf '%s\n' "$raw" > "$script"
                BINDIR=$bindir SOCK=$sock DIR=$dir timeout 6 bash "$script" 2>&1 | norm >> "$out-$impl.out"
            else
                eval "timeout 6 $bindir/dinitctl -p $sock $c" 2>&1 | norm >> "$out-$impl.out"
            fi
            echo "rc=$?" >> "$out-$impl.out"
        done
        unset IFS
        kill -9 "$dpid" 2>/dev/null
        for p in $(pgrep -f "$dir/svc" 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
        sleep 0.1
    done
    if diff -u "$out-ref.out" "$out-new.out" > "$out.diff"; then
        echo "PASS  $name"
    else
        echo "FAIL  $name"
    fi
}
