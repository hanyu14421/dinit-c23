sleep 1
echo "---START-TTY1"
ctl dinitctl start tty1
sleep 0.5
echo "---UTMP"
f=/var/run/utmp
echo "size $(wc -c < "$f")"
n=0
while [ $n -lt $(( $(wc -c < "$f") / 384 )) ]; do
    o=$(( n * 384 ))
    echo "rec$n type=$(od -An -tu4 -j$o -N4 "$f" | tr -d ' ')"
    echo "rec$n line=[$(dd if="$f" bs=1 skip=$((o+8)) count=32 2>/dev/null | tr -d '\000')]"
    echo "rec$n id=[$(dd if="$f" bs=1 skip=$((o+40)) count=4 2>/dev/null | tr -d '\000')]"
    n=$((n+1))
done
echo "---STOP-TTY1"
ctl dinitctl stop tty1
sleep 0.5
echo "---UTMP-AFTER"
f=/var/run/utmp
echo "size $(wc -c < "$f")"
n=0
while [ $n -lt $(( $(wc -c < "$f") / 384 )) ]; do
    o=$(( n * 384 ))
    echo "rec$n type=$(od -An -tu4 -j$o -N4 "$f" | tr -d ' ')"
    n=$((n+1))
done
echo "---DONE"
