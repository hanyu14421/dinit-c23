sleep 1
echo "---LIST"
ctl dinitctl list
echo "---SIGTERM"
kill -TERM 1
sleep 5
echo "---STILL-ALIVE"
