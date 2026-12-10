#!/bin/bash
B=${B:-$PWD/meson-glibc}
D=$(mktemp -d); mkdir -p $D/svc
printf 'type = internal\n' > $D/svc/boot
printf 'type = process\ncommand = /bin/sleep 300\nrestart = no\n' > $D/svc/a
printf 'type = process\ncommand = /bin/sleep 300\ndepends-on = a\n' > $D/svc/b
pkill -x dinit 2>/dev/null; sleep 0.2; rm -f $D/sock
setsid $B/dinit -d $D/svc -p $D/sock -u --quiet > $D/log 2>&1 </dev/null &
sleep 0.5
PID=$(pgrep -x dinit | head -1)
echo "start fds=$(ls /proc/$PID/fd | wc -l)"
for i in $(seq 1 100); do
  $B/dinitctl -p $D/sock start b >/dev/null 2>&1
  $B/dinitctl -p $D/sock stop b >/dev/null 2>&1
  if [ $((i % 20)) -eq 0 ]; then echo "  i=$i fds=$(ls /proc/$PID/fd | wc -l)"; fi
done
for i in $(seq 1 20); do $B/dinitctl -p $D/sock reload b >/dev/null 2>&1; done
echo "after reload fds=$(ls /proc/$PID/fd | wc -l)"
timeout 5 $B/dinitctl -p $D/sock shutdown >/dev/null 2>&1; sleep 0.4
pgrep -x dinit >/dev/null && echo "daemon still up" || echo "daemon exited"
rm -rf $D
