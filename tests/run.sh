#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/run
rm -rf "$ROOT"; mkdir -p "$ROOT"
. "$HERE/lib.sh"

prep() { echo "$ROOT/$1"; }

# ---- 1. basic process lifecycle
d=$(prep proc); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run proc "$d" "start app;status app;stop app;status app;list"

# ---- 2. exec failure
d=$(prep execfail); mkdir -p "$d/svc"
printf 'type = process\ncommand = /nonexistent/bin/prog\n' > "$d/svc/bad"
run execfail "$d" "start bad;status bad;list"

# ---- 3. restart policy / auto restart
d=$(prep restart); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\nrestart = yes\n' > "$d/svc/app"
run restart "$d" "start app;restart app;status app;stop app;status app"

# ---- 4. stop timeout + kill
d=$(prep stoptimeout); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "trap \\"\\" TERM; sleep 300"\nstop-timeout = 1\n' > "$d/svc/app"
run stoptimeout "$d" "start app;status app;stop app;status app"

# ---- 5. bgprocess with pid file
d=$(prep bgproc); mkdir -p "$d/svc"
cat > "$d/daemon.sh" <<'EOS'
#!/bin/sh
sleep 300 &
echo $! > "$PIDFILE"
EOS
chmod +x "$d/daemon.sh"
printf 'type = bgprocess\ncommand = %s/daemon.sh\npid-file = %s/app.pid\n' "$d" "$d" > "$d/svc/app"
run bgproc "$d" "start app;status app;stop app;status app;list"

# ---- 6. scripted service
d=$(prep scripted); mkdir -p "$d/svc"
printf 'type = scripted\ncommand = /bin/sh -c "echo hi; sleep 0.2"\n' > "$d/svc/app"
run scripted "$d" "start app;status app;stop app;status app"

# ---- 7. triggered service
d=$(prep triggered); mkdir -p "$d/svc"
printf 'type = internal\n' > "$d/svc/trig"
printf 'type = process\ncommand = /bin/sleep 300\ndepends-on: trig\ntype = triggered\n' > /dev/null
printf 'type = triggered\n' > "$d/svc/trig"
printf 'type = process\ncommand = /bin/sleep 300\ndepends-on: trig\n' > "$d/svc/app"
run triggered "$d" "start --no-wait app;status trig;status app;trigger trig;status trig;status app"

# ---- 8. dependencies chain
d=$(prep deps); mkdir -p "$d/svc"
printf 'type = internal\n' > "$d/svc/base"
printf 'type = internal\ndepends-on: base\n' > "$d/svc/mid"
printf 'type = internal\ndepends-on: mid\n' > "$d/svc/top"
run deps "$d" "start --no-wait top;status base;status top;stop top;status base;status top"

# ---- 9. log buffer
d=$(prep logbuf); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo BUFFERED-OUTPUT; sleep 300"\nlog-type = buffer\n' > "$d/svc/app"
run logbuf "$d" "start app;status app;stop app;status app"

# ---- 10. environment passing
d=$(prep env); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo VAR=$MYVAR > %s/env.out; sleep 300"\n' "$d" > "$d/svc/app"
run env "$d" "start app;status app;stop app"

# ---- 11. signal reporting
d=$(prep signal); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run signal "$d" "start app;status app;signal app 9;status app"
sleep 0.4
echo "killed: $(cat "$d/../signal-ref.log" 2>/dev/null | wc -l)" >/dev/null

# ---- 12. pin / unpin
d=$(prep pin); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run pin "$d" "start app;pin app;stop app;list;unpin app;status app"

# ---- 13. reload (description changed)
d=$(prep reload); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run reload "$d" "start app;reload app;status app"

# ---- 14. unload
d=$(prep unload); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run unload "$d" "start app;stop app;unload app;status app;list"

# ---- 15. predicates / is-started etc
d=$(prep predicates); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/app"
run predicates "$d" "is-started app;start app;is-started app;status app;stop app"

echo
pass=$(grep -c PASS "$HERE"/run/*.diff 2>/dev/null | grep -c ':0$' 2>/dev/null)
nfail=0; npass=0
for f in "$HERE"/run/*.diff; do
    if [ -s "$f" ]; then nfail=$((nfail+1)); else npass=$((npass+1)); fi
done
echo "==== $npass passed, $nfail failed ===="
for f in "$HERE"/run/*.diff; do [ -s "$f" ] && echo -n "$(basename "$f" .diff) "; done; echo
