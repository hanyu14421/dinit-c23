#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/run3
rm -rf "$ROOT"; mkdir -p "$ROOT"
. "$HERE/lib2.sh"
prep() { echo "$ROOT/$1"; }

# ---- 1. before/after ordering
d=$(prep ordering); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo B >> %s/order.txt; sleep 300"\n' "$d" > "$d/svc/b"
printf 'type = process\ncommand = /bin/sh -c "echo A >> %s/order.txt; sleep 300"\nafter = b\n' "$d" > "$d/svc/a"
run2 ordering "$d" "start --no-wait a;!sleep 1;!cat $DIR/order.txt;stop a;stop b"

# ---- 2. dinit-check: dependency cycle + missing dependency
d=$(prep checkcycle); mkdir -p "$d/svc"
printf 'type = internal\ndepends-on: y\n' > "$d/svc/x"
printf 'type = internal\ndepends-on: x\n' > "$d/svc/y"
printf 'type = internal\ndepends-on: nosuch\n' > "$d/svc/z"
run2 checkcycle "$d" "!$BINDIR/dinit-check --services-dir=$DIR/svc 2>&1 | sed -e 's|$DIR|DIR|g';!$BINDIR/dinit-check --services-dir=$DIR/svc x 2>&1 | sed -e 's|$DIR|DIR|g';!$BINDIR/dinit-check --services-dir=$DIR/svc z 2>&1 | sed -e 's|$DIR|DIR|g'"

# ---- 3. socket activation: what the child sees on fd 3
d=$(prep sockfd); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "ls /proc/self/fd; echo DINIT_CS_FD=$DINIT_CS_FD; sleep 300"\nsocket-listen = %s/app.sock\n' "$d" > "$d/svc/app"
run2 sockfd "$d" "start app;!sleep 0.4; pgrep -x dinit >/dev/null;stop app"

# ---- 4. restart limit
d=$(prep restartlimit); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "exit 1"\nrestart = yes\nrestart-delay = 0.1\nrestart-limit-count = 2\nrestart-limit-interval = 10\n' > "$d/svc/app"
# The settle time matters: for ~150ms after the third attempt the record is STARTING, and inside
# that window upstream may still report the pid of a child that already exited (we clear it in
# FAILURE-CONTRACT.md section 3, item 4). That window is too short to compare reliably, so this
# case compares the settled state, where both implementations agree line for line.
run2 restartlimit "$d" "start --no-wait app;!sleep 1;status app"


# ---- 5. offline dinitctl (no daemon): show-dependencies / status
d=$(prep offline); mkdir -p "$d/svc"
printf 'type = internal\n' > "$d/svc/base"
printf 'type = internal\ndepends-on: base\n' > "$d/svc/top"
run2 offline "$d" "!$BINDIR/dinitctl -o -d $DIR/svc status top 2>&1 | sed -e 's|$DIR|DIR|g';!$BINDIR/dinitctl -o -d $DIR/svc list 2>&1 | sed -e 's|$DIR|DIR|g'"

# ---- 6. dinit-monitor
d=$(prep monitor); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run2 monitor "$d" "!timeout 3 $BINDIR/dinit-monitor -p $SOCK started app stopped 2>&1 | sed -e 's|$DIR|DIR|g';start app;!sleep 0.5; !timeout 1 $BINDIR/dinit-monitor -p $SOCK started app 2>&1; stop app;!sleep 0.3"

# ---- 7. reload after changing the description
d=$(prep reload2); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run2 reload2 "$d" "start app;!printf 'type = process\\ncommand = /bin/sleep 400\\n' > \$DIR/svc/app;reload app;status --verbose app;stop app"

# ---- 8. catlog clear / signal --list
d=$(prep misc); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo XX; sleep 300"\nlog-type = buffer\n' > "$d/svc/app"
run2 misc "$d" "start app;!sleep 0.3;catlog --clear app;catlog app;signal --list | head -3"

echo
# ---- 9. load-time substitution in service descriptions (env-file, $VAR, ${VAR:-x}, $$, $/, $/{x})
d=$(prep subst); mkdir -p "$d/svc"
printf 'EV1=one\nEV2=two three\n' > "$d/e.env"
cat > "$d/svc/app" <<EOF
type = process
env-file = $d/e.env
command = /bin/echo A=\$EV1 B=\${EV2} C=\${MISSING:-dflt} D=\$\$EV1 E=\$/{EV2} F=\$EV2
restart = no
log-type = buffer
EOF
run2 subst "$d" "start app;catlog app"

# ---- 9b. malformed substitution must be rejected at load time
d=$(prep substerr); mkdir -p "$d/svc"
printf 'EV1=one\n' > "$d/e.env"
cat > "$d/svc/app" <<EOF
type = process
env-file = $d/e.env
command = /bin/echo \$/{NOPE} \${UNTERM
log-type = buffer
EOF
run2 substerr "$d" "start app;status app"

nfail=0; npass=0
for f in "$ROOT"/*.diff; do
    if [ -s "$f" ]; then nfail=$((nfail+1)); else npass=$((npass+1)); fi
done
echo "==== $npass passed, $nfail failed ===="
for f in "$ROOT"/*.diff; do [ -s "$f" ] && echo -n "$(basename "$f" .diff) "; done; echo
