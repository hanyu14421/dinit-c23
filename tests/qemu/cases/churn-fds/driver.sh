fdsnap() { ls -l /proc/1/fd 2>/dev/null | sed 's/.* -> //; s/[0-9][0-9]*/N/g' | sort | tr '\n' ' '; }

fb=$(ls /proc/1/fd | wc -l)
rb=$(awk '/VmRSS/{print $2}' /proc/1/status)

i=0
while [ $i -lt 200 ]; do
    ctl dinitctl start p1 >/dev/null 2>&1
    ctl dinitctl stop p1 >/dev/null 2>&1
    i=$((i + 1))
done
echo "---CHURN: start/stop x200 done"

# A single reading can catch a fork in flight (pipe + console fds live for a few
# microseconds); take the minimum of a few samples.
fa=999999; ra=0
k=0
while [ $k -lt 5 ]; do
    x=$(ls /proc/1/fd | wc -l)
    [ "$x" -lt "$fa" ] && fa=$x
    y=$(awk '/VmRSS/{print $2}' /proc/1/status)
    [ "$y" -lt "$ra" ] && ra=$y
    k=$((k + 1))
    sleep 0.1
done
if [ $((fa - fb)) -le 2 ]; then
    echo "---FDS: OK"
else
    echo "---FDS: LEAK ($((fa - fb))) after $(fdsnap)"
fi
[ $((ra - rb)) -le 4096 ] && echo "---RSS: OK" || echo "---RSS: LEAK"
echo "---DONE"
