#!/bin/bash
# Build an initramfs that boots dinit as PID 1 inside QEMU.
#
#   usage: build-initramfs.sh <bindir> <out.cpio> <variant>
#
# <bindir>  directory holding dinit, dinitctl, dinit-monitor
# <variant> "static"  – binaries are statically linked (the musl build)
#           "dynamic" – copy the glibc/libstdc++ runtime as well (upstream build)
#
# The resulting rootfs is deliberately tiny: busybox (static), the dinit binaries,
# one service directory, and a recording /sbin/shutdown.  Everything dinit needs at
# PID 1 (real /dev/console, real reboot()/poweroff(), utmp file) therefore comes from
# the kernel and from this rootfs, not from a stub mounted over a host path.
set -eu

BINDIR=$(cd "$1" && pwd)
OUT=$2
VARIANT=${3:-static}

BUSYBOX=${BUSYBOX:-/home/user/dinit-qemu/sysroot/bin/busybox}
MKCPIO=${MKCPIO:-$(dirname "$0")/mkcpio.py}

WORK=$(mktemp -d /tmp/dinit-initramfs.XXXXXX)
R=$WORK/root
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$R"/{bin,sbin,etc/dinit.d,dev,proc,sys,tmp,run,var/run,var/log,root}

# --- minimal user database ---------------------------------------------------
# `run-as` needs the name resolvable, and `initgroups()` walks /etc/group, so a test
# account with two supplementary groups is what makes the USE_INITGROUPS path observable.
cat > "$R/etc/passwd" <<'PASSWD'
root:x:0:0:root:/root:/bin/sh
testuser:x:1000:1000:Test User:/:/bin/sh
PASSWD
cat > "$R/etc/group" <<'GROUP'
root:x:0:
testgroup:x:1000:
extra1:x:1001:testuser
extra2:x:1002:testuser
GROUP

# --- busybox and its applets -------------------------------------------------
cp "$BUSYBOX" "$R/bin/busybox"
chmod +x "$R/bin/busybox"
# `busybox --install -s` would point every applet at the *build host* path of the
# binary (e.g. /tmp/.../busybox), which does not exist inside the VM. Link to the
# in-VM path explicitly instead.
for app in $("$R/bin/busybox" --list); do
    [ "$app" = busybox ] && continue
    ln -sf /bin/busybox "$R/bin/$app"
for d in sbin usr/bin usr/sbin; do :; done
done

# --- dinit -------------------------------------------------------------------
cp "$BINDIR/dinit" "$BINDIR/dinitctl" "$R/bin/"
[ -f "$BINDIR/dinit-monitor" ] && cp "$BINDIR/dinit-monitor" "$R/bin/"
chmod +x "$R/bin/dinit" "$R/bin/dinitctl" 2>/dev/null || true
# The real shutdown binary, under a different name: /sbin/shutdown is the recording stub,
# so a case that wants to exercise reboot()/RB_KEXEC itself calls /bin/shutdown-real.
if [ -f "$BINDIR/shutdown" ]; then
    cp "$BINDIR/shutdown" "$R/bin/shutdown-real"
    chmod +x "$R/bin/shutdown-real"
fi

if [ "$VARIANT" = dynamic ]; then
    mkdir -p "$R/lib/x86_64-linux-gnu" "$R/lib64"
    for lib in $(ldd "$BINDIR/dinit" "$BINDIR/dinitctl" | awk '/=> \//{print $3}' | sort -u); do
        cp "$lib" "$R/lib/x86_64-linux-gnu/"
    done
    cp /lib64/ld-linux-x86-64.so.2 "$R/lib64/"
    # ldd on the copied libs may still need their own deps; resolve one more level.
    for lib in "$R"/lib/x86_64-linux-gnu/*.so*; do
        for dep in $(ldd "$lib" 2>/dev/null | awk '/=> \//{print $3}' | sort -u); do
            [ -e "$R/lib/x86_64-linux-gnu/$(basename "$dep")" ] || \
                cp "$dep" "$R/lib/x86_64-linux-gnu/"
        done
    done
fi

# --- recording shutdown helper ----------------------------------------------
# Prints to the console (so the message is part of the diffed transcript), records the
# exact arguments, and *really* performs the action so reboot()/poweroff() system calls
# are exercised for real.  QEMU runs with -no-reboot, so a reboot terminates the VM.
cat > "$R/sbin/shutdown" <<'EOF'
#!/bin/sh
echo "SHUTDOWN-CALLED: $*"
echo "CALLED: $*" >> /calls.log
sync
case " $* " in
    *" -r "*) echo "SHUTDOWN-ACTION: reboot";  reboot -f ;;
    *" -p "*) echo "SHUTDOWN-ACTION: poweroff"; poweroff -f ;;
    *" -k "*) echo "SHUTDOWN-ACTION: kexec" ;;
    *)        echo "SHUTDOWN-ACTION: halt";    halt -f ;;
esac
EOF
chmod +x "$R/sbin/shutdown"
# dinit execs <SBINDIR>/shutdown, which is /usr/sbin/shutdown for both builds here.
mkdir -p "$R/usr/sbin"
ln -s /sbin/shutdown "$R/usr/sbin/shutdown"

# --- services ----------------------------------------------------------------
# `boot` is what the system manager starts; `driver` runs the scripted checks and is
# where each test case plugs in its own actions.
cat > "$R/etc/dinit.d/boot" <<'EOF'
type = internal
waits-for = driver
EOF

cat > "$R/etc/dinit.d/driver" <<'EOF'
type = scripted
command = /bin/sh /driver.sh
EOF

# A case can replace the boot service definition and the driver script:
#   BOOT_FILE=/path/boot  DRIVER_FILE=/path/driver.sh
if [ -n "${BOOT_FILE:-}" ]; then
    cp "$BOOT_FILE" "$R/etc/dinit.d/boot"
fi
if [ -n "${DRIVER_FILE:-}" ]; then
    cp "$DRIVER_FILE" "$R/driver.sh"
    chmod +x "$R/driver.sh"
else
    printf '#!/bin/sh\necho "DRIVER: no script supplied"\n' > "$R/driver.sh"
    chmod +x "$R/driver.sh"
fi

cat > "$R/etc/dinit.d/p1" <<'EOF'
type = process
command = /bin/sleep 300
EOF

cat > "$R/etc/dinit.d/failsvc" <<'EOF'
type = process
command = /nonexistent/definitely-not-here
EOF

cat > "$R/etc/dinit.d/recovery" <<'EOF'
type = process
command = /bin/sleep 300
EOF

# Extra service definitions supplied by a test case.
if [ -n "${SERVICES_DIR:-}" ]; then
    for f in "$SERVICES_DIR"/*; do
        [ -e "$f" ] && cp "$f" "$R/etc/dinit.d/"
    done
fi

# --- /init -------------------------------------------------------------------
cat > "$R/init" <<'EOF'
#!/bin/sh
export PATH=/bin:/sbin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
mount -t tmpfs tmp /tmp
# cgroup v2, for the run-in-cgroup case (dinit only attaches to an existing group)
mkdir -p /sys/fs/cgroup
mount -t cgroup2 none /sys/fs/cgroup 2>/dev/null
mount -t tmpfs run /run
mkdir -p /run /var/run /var/log
# utmp: dinit only writes records when the file exists (like a real system would have)
: > /var/run/utmp
echo "INIT: starting dinit as PID $$"
exec /bin/dinit -d /etc/dinit.d "$@" < /dev/console > /dev/console 2>&1
EOF
chmod +x "$R/init"

python3 "$MKCPIO" "$R" "$OUT"
echo "built $OUT ($(stat -c%s "$OUT") bytes)"