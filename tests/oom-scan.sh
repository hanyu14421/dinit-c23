#!/bin/bash
# Scan OOM injection points across a reload that rewrites a dependency.
#
#   B=/path/to/builddir LO=1 MAX=400 bash tests/oom-scan.sh 400
#
# Each N runs one daemon with OOM_FAIL_AT=N; the gate file is touched only after the
# services are up, so the counter covers the reload path and not startup.
B=${B:-$PWD/meson-glibc}
D=$(mktemp -d)
MAX=${1:-120}
SOCK=$D/dinit.sock
GATE=$D/gate
LIB=${LIB:-/tmp/liboom.so}
TRACE=${TRACE:-$D/scan.tsv}
mkdir -p $D/svc
trap 'pkill -x dinit 2>/dev/null; rm -rf $D' EXIT
printf 'type = internal\n' > $D/svc/boot
printf 'type = process\ncommand = /bin/sleep 300\n' > $D/svc/a
printf 'type = process\ncommand = /bin/sleep 300\n' > $D/svc/c
cd /tmp
printf 'N\treload\tb_after_stop_a\tverdict\n' > $TRACE
for N in $(seq ${LO:-1} $MAX); do
    pkill -x dinit 2>/dev/null; sleep 0.12
    rm -f $SOCK $GATE
    printf 'type = process\ncommand = /bin/sleep 300\ndepends-on = a\n' > $D/svc/b
    ( LD_PRELOAD=$LIB OOM_FAIL_AT=$N OOM_GATE_FILE=$GATE \
        setsid $B/dinit -d $D/svc -p $SOCK -u --quiet > $D/log-$N 2>&1 < /dev/null & )
    sleep 0.45
    $B/dinitctl -p $SOCK start c >/dev/null 2>&1
    $B/dinitctl -p $SOCK start b >/dev/null 2>&1
    printf 'type = process\ncommand = /bin/sleep 300\ndepends-on = c\n' > $D/svc/b
    touch $GATE
    out=$(timeout 5 $B/dinitctl -p $SOCK reload b 2>&1)
    rm -f $GATE
    alive=$(pgrep -x dinit >/dev/null && echo yes || echo no)
    timeout 5 $B/dinitctl -p $SOCK stop a >/dev/null 2>&1
    sleep 0.3
    # is b still running?
    bstate=$(timeout 5 $B/dinitctl -p $SOCK list 2>/dev/null | grep -E ' b( |$)' | head -1)
    case "$bstate" in
        *"pid"*) bst=running ;;
        *) bst=stopped ;;
    esac
    case "$out" in
        *reloaded*) r=ok ;;
        *"could not reload"*) r=refused ;;
        *"out of memory"*) r=oom ;;
        "") r=none ;;
        *) r=other ;;
    esac
    v=""
    if [ "$alive" = no ]; then v=CRASH
    elif [ "$r" = ok ] && [ "$bst" = stopped ]; then v=INCONSISTENT
    elif [ "$r" = refused ] && [ "$bst" = running ]; then v=INCONSISTENT
    elif [ "$r" = oom ] && [ "$bst" = running ]; then v=ok
    elif [ "$r" = none ]; then v=NO_REPLY
    elif [ "$r" = other ]; then v=OTHER
    else v=ok
    fi
    printf '%s\t%s\t%s\t%s\n' "$N" "$r" "$bst" "$v" >> $TRACE
done
pkill -x dinit 2>/dev/null
awk -F'\t' 'NR>1{c[$4]++} END{for (k in c) printf "%s=%d ", k, c[k]; print ""}' $TRACE
awk -F'\t' 'NR>1 && $4!="ok"{print}' $TRACE | head -30