echo "---START"
ctl dinitctl start p1
sleep 0.4
echo "---CATLOG"
ctl dinitctl catlog p1
echo "---STATUS"
ctl dinitctl status p1
echo "---STOP"
ctl dinitctl stop p1
echo "---STATUS2"
ctl dinitctl status p1
echo "---DONE"
