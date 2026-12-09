#!/bin/bash
# Dual-implementation behaviour comparison harness.
ROOT=${ROOT:-$(dirname "$0")/run}
REF=${DINIT_REF:-/home/user/.doubao/agent_mode/workspace/ref/dinit-master/src}
NEW=${DINIT_NEW:-/home/user/Doubao/chats/38459328866063362/dinit-c23/build/glibc}
RESULT_FILE=${RESULT_FILE:-/dev/null}

norm() {
    sed -E -e 's/0x[0-9a-f]+/0xADDR/g' \
           -e 's/\[ ?[0-9]+ ?[0-9]+ ?\]/[ PID ]/g' \
           -e 's/(Process ID|pid|PID)[ :=]*[0-9]+/\1 N/g' \
           -e 's/[0-9]{4}-[0-9]{2}-[0-9]{2}[ T][0-9:.]+//g' \
           -e 's/[0-9]+(\.[0-9]+)? ?(ms|s|sec|us)\b/N\1/g'
}

case_dir() { echo "$ROOT/$1"; }

# run <name> <dir> "<cmd1;cmd2;...>"
run() {
    local name=$1 dir=$2 cmds=$3
    mkdir -p "$dir"
    if [ ! -f "$dir/svc/boot" ]; then
        printf 'type = internal\n' > "$dir/svc/boot"
    fi
    local out="$ROOT/$name"
    : > "$out-ref.out"; : > "$out-new.out"
    for impl in ref new; do
        local bindir sock log dpid
        if [ $impl = ref ]; then bindir=$REF; else bindir=$NEW; fi
        sock="$dir-$impl.sock"; log="$out-$impl.log"
        rm -f "$sock"
        printf '### startup log\n' >> "$out-$impl.out"
        setsid "$bindir/dinit" -d "$dir/svc" -p "$sock" -u --quiet > "$log" 2>&1 < /dev/null &
        dpid=$!
        for i in $(seq 1 40); do [ -S "$sock" ] && break; sleep 0.05; done
        printf '### commands\n' >> "$out-$impl.out"
        local IFS=';'
        for c in $cmds; do
            printf -- '--- %s\n' "$c" >> "$out-$impl.out"
            eval "timeout 6 $bindir/dinitctl -p $sock $c" 2>&1 | norm >> "$out-$impl.out"
            echo "rc=${PIPESTATUS[0]}" >> "$out-$impl.out"
        done
        unset IFS
        kill -9 "$dpid" 2>/dev/null
        # clean up any stragglers belonging to this dir
        for p in $(pgrep -f "$dir/svc" 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
        sleep 0.1
    done
    if diff -u "$out-ref.out" "$out-new.out" > "$out.diff"; then
        echo "PASS  $name"
        [ -n "$RESULT_FILE" ] && echo "PASS $name" >> "$RESULT_FILE"
    else
        echo "FAIL  $name"
        [ -n "$RESULT_FILE" ] && echo "FAIL $name" >> "$RESULT_FILE"
    fi
}
