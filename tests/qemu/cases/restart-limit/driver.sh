# The restart cycle is ~50 ms, so sampling intermediate states is a race. Wait for the
# limit to be hit and compare the settled state plus the two transcripts: the service
# log buffer (BOOT-ATTEMPT / restart notes, order guaranteed by the buffer) and the
# daemon console (permission-free, but the [ OK ]/[STOPPD] lines interleave with the
# child's own console writes, which is why the child writes to the buffer instead).
sleep 3
echo "---CATLOG"
ctl dinitctl catlog p1
echo "---STATUS"
ctl dinitctl status p1
echo "---DONE"
