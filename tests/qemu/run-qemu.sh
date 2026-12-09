#!/bin/bash
# Boot one initramfs in QEMU and dump the serial console.
#
#   usage: run-qemu.sh <initramfs.cpio> [timeout-seconds] [extra-kernel-args]
#
# QEMU is the extracted Ubuntu build from setup-qemu.sh; the kernel is Alpine's
# vmlinuz-virt (devtmpfs, virtio, ttyS0 built in).  -no-reboot turns a guest reboot
# into a QEMU exit, so a successful reboot() is observable from the outside.
set -u

CACHE=${QEMU_DIR:-/home/user/dinit-qemu}
QEMU=$CACHE/sysroot/usr/bin/qemu-system-x86_64
KERNEL=$CACHE/vmlinuz-virt
BIOS=$CACHE/sysroot/usr/share/seabios/bios-256k.bin
SHARE=$CACHE/sysroot/usr/share/qemu

INITRD=$1
TIMEOUT=${2:-25}
EXTRA=${3:-}

export LD_LIBRARY_PATH=$CACHE/sysroot/usr/lib/x86_64-linux-gnu:$CACHE/sysroot/lib/x86_64-linux-gnu
export QEMU_MODULE_DIR=$CACHE/sysroot/usr/lib/x86_64-linux-gnu/qemu

exec timeout "$TIMEOUT" "$QEMU" \
    -m 256 -vga none -net none -no-reboot \
    -kernel "$KERNEL" -initrd "$INITRD" \
    -append "console=ttyS0 rdinit=/init panic=-1 quiet $EXTRA" \
    -display none -monitor none -serial stdio \
    -bios "$BIOS" -L "$SHARE" 2>&1