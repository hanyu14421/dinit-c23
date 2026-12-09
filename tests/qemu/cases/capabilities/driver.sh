echo "---START"
ctl dinitctl start p1
sleep 0.4
echo "---CATLOG"
ctl dinitctl catlog p1
echo "---STOP"
ctl dinitctl stop p1
sleep 0.5
echo "---DONE"
