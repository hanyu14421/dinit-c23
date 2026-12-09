sleep 0.5
echo "---LIST1"
ctl dinitctl list
echo "---START"
ctl dinitctl start p1
echo "---STATUS"
ctl dinitctl status p1
echo "---LIST2"
ctl dinitctl list
echo "---ISSTARTED"
ctl dinitctl is-started p1
echo "---DONE"
