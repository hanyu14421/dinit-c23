sleep 1
echo "---LIST"
ctl dinitctl list
echo "---SIGINT"
kill -INT 1
sleep 5
echo "---STILL-ALIVE"
