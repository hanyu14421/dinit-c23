#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/run4
rm -rf "$ROOT"; mkdir -p "$ROOT"
. "$HERE/lib2.sh"
prep() { echo "$ROOT/$1"; }

# ---- parse errors reported by dinit-check (no daemon needed)
d=$(prep parse); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 1\nnonsense-setting = 3\n' > "$d/svc/a"
printf 'type = process\n' > "$d/svc/b"
printf 'type = bogus\ncommand = /bin/true\n' > "$d/svc/c"
printf 'type = process\ncommand = /bin/sleep 1\nstop-timeout = abc\n' > "$d/svc/d"
printf 'type = process\ncommand = /bin/sleep 1\nrestart = maybe\n' > "$d/svc/e"
printf 'type = internal\ndepends-on: f\n' > "$d/svc/f2"
printf 'type = process\ncommand = /bin/echo ${UNTERM\n' > "$d/svc/g"
printf 'type = process\ncommand = /bin/echo $$-bad\n' > "$d/svc/h"
cat > "$d/check.sh" <<'EOSH'
for s in a b c d e f2 g h; do
    echo "== $s"
    "$BINDIR/dinit-check" --services-dir="$DIR/svc" "$s" 2>&1 | sed -e "s|$DIR|DIR|g"
    echo "rc=$?"
done
EOSH
run2 parse "$d" "!bash \$DIR/check.sh"

# ---- K. default permissions of log files and activation sockets (upstream: 0600 / 0666)
d=$(prep perms); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sh -c "echo hi; sleep 60"\nlog-type = file\nlogfile = %s/app.log\n' "$d" > "$d/svc/logged"
printf 'type = process\ncommand = /bin/sh -c "sleep 60"\nsocket-listen = %s/app.sock\n' "$d" > "$d/svc/sock"
printf 'type = process\ncommand = /bin/sh -c "sleep 60"\nlog-type = file\nlogfile = %s/explicit.log\nlogfile-permissions = 0644\n' "$d" > "$d/svc/explicit"
run2 perms "$d" "start logged;start sock;start explicit;!sleep 0.6; \
!stat -c 'log %a' $DIR/app.log;!stat -c 'log-explicit %a' $DIR/explicit.log; \
!stat -c 'sock %a %F' $DIR/app.sock;!head -1 $DIR/app.log;stop logged;stop sock;stop explicit"

echo
nfail=0; npass=0
for f in "$ROOT"/*.diff; do
    if [ -s "$f" ]; then nfail=$((nfail+1)); else npass=$((npass+1)); fi
done
echo "==== $npass passed, $nfail failed ===="
for f in "$ROOT"/*.diff; do [ -s "$f" ] && echo -n "$(basename "$f" .diff) "; done; echo
