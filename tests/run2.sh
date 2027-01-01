#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/run2
rm -rf "$ROOT"; mkdir -p "$ROOT"
. "$HERE/lib2.sh"
prep() { echo "$ROOT/$1"; }

# ---- A. setenv / unsetenv / env-file / service env
d=$(prep envctl); mkdir -p "$d/svc"
printf 'FOO=fromfile\nSHARED=file\n' > "$d/environ"
printf 'type = process\ncommand = /bin/sh -c "echo E1=$FOO E2=$BAR E3=$SHARED; sleep 300"\nenv-file = %s/environ\n' "$d" > "$d/svc/app"
run2 envctl "$d" "setenv BAR=fromctl;start app;!grep -c . \$DIR/../envctl-new.out >/dev/null; stop app;unsetenv BAR;setenv;status app"

# ---- B. catlog
d=$(prep catlog); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo line-one; echo line-two; sleep 300"\nlog-type = buffer\n' > "$d/svc/app"
run2 catlog "$d" "start app;catlog app;stop app"

# ---- C. add-dep / rm-dep
d=$(prep addrmdep); mkdir -p "$d/svc"
printf 'type = internal\n' > "$d/svc/b1"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run2 addrmdep "$d" "add-dep regular app b1;start --no-wait app;status b1;rm-dep regular app b1;list"

# ---- D. waits-for (soft dependency)
d=$(prep waitsfor); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "sleep 1; exit 0"\n' > "$d/svc/slow"
printf 'type = process\ncommand = /bin/sleep 300\nwaits-for = slow\n' > "$d/svc/app"
run2 waitsfor "$d" "start --no-wait app;status app;!sleep 2;status app;stop app"

# ---- E. status --verbose
d=$(prep verbose); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\nrestart = yes\n' > "$d/svc/app"
run2 verbose "$d" "start app;status --verbose app;stop app"

# ---- F. dinit-check on the service dir
d=$(prep check); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/ok"
printf 'type = process\ncommand = /bin/sleep 300\nbogus-setting = 1\n' > "$d/svc/bad"
run2 check "$d" "!\$BINDIR/dinit-check --services-dir=\$DIR/svc 2>&1 | sed -e 's|\$DIR|DIR|g';!\$BINDIR/dinit-check --services-dir=\$DIR/svc ok 2>&1 | sed -e 's|\$DIR|DIR|g';!\$BINDIR/dinit-check --services-dir=\$DIR/svc bad 2>&1 | sed -e 's|\$DIR|DIR|g'"

# ---- G. log-type = file
d=$(prep logfile); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo tofile; sleep 300"\nlog-type = file\nlogfile = %s/app.log\n' "$d" > "$d/svc/app"
run2 logfile "$d" "start app;!sleep 0.3; cat \$DIR/../logfile-new.out >/dev/null; !cat \$DIR/app.log 2>/dev/null;stop app"

# ---- H. rlimit / nice / run-as
d=$(prep limits); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\nrlimit-nofile = 128:128\nnice = 5\nrun-as = %s\n' "$(id -un)" > "$d/svc/app"
run2 limits "$d" "start app;status --verbose app;stop app"

# ---- I. socket activation creates the listening socket
d=$(prep socketact); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo ready; sleep 300"\nsocket-listen = %s/app.sock\n' "$d" > "$d/svc/app"
run2 socketact "$d" "start app;!test -S \$DIR/app.sock && echo HAVE-SOCKET || echo NO-SOCKET;status app;stop app"

# ---- J. auto-restart with delay
d=$(prep restartdelay); mkdir -p "$d/svc"
# restart-delay must be much longer than the sample time: with 0.5s the query at t=1.5s landed
# on the edge of the 0.2s run window and roughly one run in eight compared two different reply
# branches (restart-delay wait vs. live child), which is a race in the case, not in the product.
printf 'type = process\ncommand = /bin/sh -c "sleep 0.2; exit 1"\nrestart = yes\nrestart-delay = 5\n' > "$d/svc/app"
run2 restartdelay "$d" "start --no-wait app;!sleep 1.5;status app;stop app"

# ---- K. shutdown of user daemon
d=$(prep shutdown); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run2 shutdown "$d" "start app;shutdown;!sleep 0.5; pgrep -c -f '\$DIR/svc' || true"

# ---- L. catlog on a service that never asked to log (default log-type = none)
d=$(prep catlog-none); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo hi; sleep 30"\n' > "$d/svc/app"
run2 catlog-none "$d" "start app;catlog app;stop app"

# ---- M. service settings that only exist in later upstream versions
d=$(prep late-settings); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "sleep 30"\nlogfile = %s/l.log\nlogfile-permissions = 0640\nlog-buffer-size = 1024\nfailure-conditions = process-stops\nrestart = on-failure\ntermsignal = TERM\nioprio = best-effort:4\noom-score-adj = 50\n' "$d" > "$d/svc/app"
printf 'type = internal\nprepared-by = app\n' > "$d/svc/prep"
run2 late-settings "$d" "start app;!stat -c '%a' \$DIR/l.log; !grep -c . \$DIR/../late-settings-new.out >/dev/null; status app; stop app"

echo
nfail=0; npass=0
for f in "$ROOT"/*.diff; do
    if [ -s "$f" ]; then nfail=$((nfail+1)); else npass=$((npass+1)); fi
done
echo "==== $npass passed, $nfail failed ===="
for f in "$ROOT"/*.diff; do [ -s "$f" ] && echo -n "$(basename "$f" .diff) "; done; echo
