#!/bin/bash
# Ordering-link (before/after) reload tests: a reload must replace the ordering
# links, not accumulate them. A bgprocess whose pid-file never appears acts as a
# "stuck starting" service, so an ordering link to it is observable from outside.
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/run5
rm -rf "$ROOT"; mkdir -p "$ROOT"
. "$HERE/lib2.sh"
prep() { echo "$ROOT/$1"; }

# ---- B1. 'after' is replaced: a stale link would keep blocking on the old target
d=$(prep after-replace); mkdir -p "$d/svc"
printf 'type = bgprocess\ncommand = /bin/sleep 300\npid-file = %s/a.pid\n' "$d" > "$d/svc/a"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/e"
printf 'type = process\ncommand = /bin/sleep 300\nafter = a\n' > "$d/svc/b"
run2 after-replace "$d" "!
!nohup \$BINDIR/dinitctl -p \$SOCK start a >/dev/null 2>&1 &
sleep 1
echo 'before reload:'
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b
printf 'type = process\ncommand = /bin/sleep 300\nafter = e\n' > \$DIR/svc/b
\$BINDIR/dinitctl -p \$SOCK reload b
nohup \$BINDIR/dinitctl -p \$SOCK start b >/dev/null 2>&1 &
sleep 1
echo 'after reload:'
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b"

# ---- B2. 'after' removed entirely
d=$(prep after-remove); mkdir -p "$d/svc"
printf 'type = bgprocess\ncommand = /bin/sleep 300\npid-file = %s/a.pid\n' "$d" > "$d/svc/a"
printf 'type = process\ncommand = /bin/sleep 300\nafter = a\n' > "$d/svc/b"
run2 after-remove "$d" "!
!nohup \$BINDIR/dinitctl -p \$SOCK start a >/dev/null 2>&1 &
sleep 1
echo 'before reload:'
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b
printf 'type = process\ncommand = /bin/sleep 300\n' > \$DIR/svc/b
\$BINDIR/dinitctl -p \$SOCK reload b
nohup \$BINDIR/dinitctl -p \$SOCK start b >/dev/null 2>&1 &
sleep 1
echo 'after reload:'
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b"

# ---- B3. 'before' is replaced (that link lives on the other record)
d=$(prep before-replace); mkdir -p "$d/svc"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/a"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/e"
printf 'type = process\ncommand = /bin/sleep 300\nbefore = a\n' > "$d/svc/b"
run2 before-replace "$d" "!
\$BINDIR/dinitctl -p \$SOCK start b
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
printf 'type = process\ncommand = /bin/sleep 300\nbefore = e\n' > \$DIR/svc/b
\$BINDIR/dinitctl -p \$SOCK reload b
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK start a
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b
\$BINDIR/dinitctl -p \$SOCK stop a"

# ---- B4. repeating a reload must not accumulate links
d=$(prep repeat-reload); mkdir -p "$d/svc"
printf 'type = bgprocess\ncommand = /bin/sleep 300\npid-file = %s/a.pid\n' "$d" > "$d/svc/a"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/e"
printf 'type = process\ncommand = /bin/sleep 300\nafter = a\n' > "$d/svc/b"
run2 repeat-reload "$d" "!
!nohup \$BINDIR/dinitctl -p \$SOCK start a >/dev/null 2>&1 &
sleep 1
printf 'type = process\ncommand = /bin/sleep 300\nafter = e\n' > \$DIR/svc/b
\$BINDIR/dinitctl -p \$SOCK reload b
\$BINDIR/dinitctl -p \$SOCK reload b
\$BINDIR/dinitctl -p \$SOCK reload b
nohup \$BINDIR/dinitctl -p \$SOCK start b >/dev/null 2>&1 &
sleep 1
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b"

# ---- B5. swapping the two ordering targets in one reload
d=$(prep swap); mkdir -p "$d/svc"
printf 'type = bgprocess\ncommand = /bin/sleep 300\npid-file = %s/a.pid\n' "$d" > "$d/svc/a"
printf 'type = process\ncommand = /bin/sleep 300\n' > "$d/svc/e"
printf 'type = process\ncommand = /bin/sleep 300\nbefore = e\nafter = a\n' > "$d/svc/b"
run2 swap "$d" "!
!nohup \$BINDIR/dinitctl -p \$SOCK start a >/dev/null 2>&1 &
sleep 1
printf 'type = process\ncommand = /bin/sleep 300\nbefore = a\nafter = e\n' > \$DIR/svc/b
\$BINDIR/dinitctl -p \$SOCK reload b
nohup \$BINDIR/dinitctl -p \$SOCK start b >/dev/null 2>&1 &
sleep 1
\$BINDIR/dinitctl -p \$SOCK list | grep -E ' b( |\$)'
\$BINDIR/dinitctl -p \$SOCK stop b"

echo
nfail=0; npass=0
for f in "$ROOT"/*.diff; do
    if [ -s "$f" ]; then nfail=$((nfail+1)); else npass=$((npass+1)); fi
done
echo "==== $npass passed, $nfail failed ===="
for f in "$ROOT"/*.diff; do [ -s "$f" ] && echo -n "$(basename "$f" .diff) "; done; echo