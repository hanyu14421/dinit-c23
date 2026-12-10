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
printf 'N\treload\tstop_a\tb_state\tverdict\n' > $TRACE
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
    stopout=$(timeout 5 $B/dinitctl -p $SOCK stop a 2>&1)
    case "$stopout" in
        *dependents*) st=blocked ;;
        "") st=none ;;
        *) st=stopped ;;
    esac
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
    # Expected outcome: a reload that took effect drops the dependency on a, so stopping a
    # succeeds and b keeps running. A reload that was refused or failed on OOM leaves the old
    # dependency in place, so stopping a is blocked by that dependent and b keeps running.
    # Either way b must still be running; only the stop result distinguishes the two.
    if [ "$alive" = no ]; then
        v=CRASH
    elif [ "$bst" != running ]; then
        v=INCONSISTENT_DEP_GONE
    elif [ "$r" = ok ] && [ "$st" = stopped ]; then
        v=ok
    elif { [ "$r" = refused ] || [ "$r" = oom ]; } && [ "$st" = blocked ]; then
        v=ok
    else
        v=INCONSISTENT_OTHER
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$N" "$r" "$st" "$bst" "$v" >> $TRACE
done
pkill -x dinit 2>/dev/null
awk -F'\t' 'NR>1{c[$5]++} END{for (k in c) printf "%s=%d ", k, c[k]; print ""}' $TRACE
awk -F'\t' 'NR>1 && $5!="ok"{print}' $TRACE | head -30