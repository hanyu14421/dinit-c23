#!/bin/bash
# 手工端到端检查：daemon 侧的 socket fd 是否都带 FD_CLOEXEC。
# 用法：cloexec-check.sh <build-dir>
B=$1
D=$(mktemp -d); mkdir -p $D/svc
printf 'type = internal\n' > $D/svc/boot
printf 'type = process\noptions = pass-cs-fd\ncommand = /bin/sleep 300\nrestart = no\n' > $D/svc/a
pkill -x dinit 2>/dev/null; sleep 0.2
setsid $B/dinit -d $D/svc -p $D/sock -u --quiet > $D/log 2>&1 </dev/null &
sleep 0.6
PID=$(pgrep -x dinit | head -1)
$B/dinitctl -p $D/sock start a >/dev/null 2>&1
sleep 0.4
echo "dinit pid=$PID"
bad=0; good=0
for f in /proc/$PID/fd/*; do
  n=$(basename "$f")
  tgt=$(readlink "$f")
  case "$tgt" in
    socket:*) flags=$(grep -o 'flags:.*' /proc/$PID/fdinfo/$n | awk '{print $2}')
              if (( (16#$flags) & 16#2000000 )); then good=$((good+1));
              else bad=$((bad+1)); echo "  NO-CLOEXEC fd=$n $tgt"; fi ;;
  esac
done
echo "socket fds with CLOEXEC=$good without=$bad"
$B/dinitctl -p $D/sock shutdown >/dev/null 2>&1; sleep 0.3
pkill -x dinit 2>/dev/null
rm -rf $D
[ $bad -eq 0 ]
