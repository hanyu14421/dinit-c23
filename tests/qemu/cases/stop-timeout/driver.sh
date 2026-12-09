sleep 1
echo "---START-BADSVC"
ctl dinitctl start badsvc
sleep 2
echo "---LIST"
ctl dinitctl list
echo "---STOP-BADSVC"
ctl dinitctl stop badsvc
sleep 2
echo "---LIST2"
ctl dinitctl list
echo "---DONE"
