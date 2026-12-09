mkdir -p /sys/fs/cgroup/testgrp

fb=$(ls /proc/1/fd | wc -l)
rb=$(awk '/VmRSS/{print $2}' /proc/1/status)

i=0
while [ $i -lt 100 ]; do
    ctl dinitctl start p1 >/dev/null 2>&1
    ctl dinitctl stop p1 >/dev/null 2>&1
    i=$((i + 1))
done
sleep 0.3

fa=$(ls /proc/1/fd | wc -l)
ra=$(awk '/VmRSS/{print $2}' /proc/1/status)

echo "---LOOP 100 start/stop done"
[ $((fa - fb)) -le 2 ] && echo "---FDS: OK" || echo "---FDS: LEAK"
[ $((ra - rb)) -le 4096 ] && echo "---RSS: OK" || echo "---RSS: LEAK"

# the group is ours and must stay; no process may be left inside it
echo "---GROUP: $(ls -d /sys/fs/cgroup/testgrp 2>&1)"
n=$(wc -l < /sys/fs/cgroup/testgrp/cgroup.procs 2>/dev/null || echo x)
[ "$n" = 0 ] && echo "---CGROUP-RESIDUE: none" || echo "---CGROUP-RESIDUE: $n"
echo "---DONE"
