echo "---CGROUP-FS"
ls /sys/fs/cgroup/cgroup.procs 2>&1
mkdir -p /sys/fs/cgroup/testgrp
echo "---START"
ctl dinitctl start p1
sleep 0.4
echo "---CATLOG"
ctl dinitctl catlog p1
echo "---CGROUP-PROCS"
for p in $(cat /sys/fs/cgroup/testgrp/cgroup.procs); do echo "PROC: $p"; done
echo "---CGROUP-NAME"
cat /proc/$(cat /sys/fs/cgroup/testgrp/cgroup.procs | head -1)/comm 2>&1
echo "---STOP"
ctl dinitctl stop p1
sleep 0.5
echo "---DONE"
