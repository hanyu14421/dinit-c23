echo "---KEXEC-HELP"
ctl /bin/shutdown-real --help
echo "---KEXEC-RUN"
timeout 5 /bin/shutdown-real --system -k
echo "---AFTER rc=$?"
