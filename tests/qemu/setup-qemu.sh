#!/bin/bash
# Fetch everything needed to boot dinit as PID 1 in QEMU, without root.
#
#   usage: setup-qemu.sh [cache-dir]
#
# Produces (default cache dir /home/user/dinit-qemu):
#   sysroot/usr/bin/qemu-system-x86_64   QEMU 6.2 (Ubuntu jammy debs, extracted, no root)
#   sysroot/bin/busybox                  static busybox (applets, sh, mount, reboot, ...)
#   vmlinuz-virt                         Alpine 6.6 kernel (virt flavour: devtmpfs, ttyS0)
#
# Nothing is installed system-wide: QEMU is run with LD_LIBRARY_PATH/QEMU_MODULE_DIR
# pointing into the extracted tree (see run-qemu.sh).
set -eu

CACHE=${1:-/home/user/dinit-qemu}
MIRROR=${MIRROR:-https://mirrors.tuna.tsinghua.edu.cn/ubuntu}
ALPINE=${ALPINE:-https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/netboot}

mkdir -p "$CACHE/debs"
cd "$CACHE"

if [ ! -x sysroot/usr/bin/qemu-system-x86_64 ]; then
    PKGS="
    pool/main/q/qemu/qemu-system-x86_6.2+dfsg-2ubuntu6_amd64.deb
    pool/main/q/qemu/qemu-system-common_6.2+dfsg-2ubuntu6_amd64.deb
    pool/main/q/qemu/qemu-system-data_6.2+dfsg-2ubuntu6_all.deb
    pool/main/b/busybox/busybox-static_1.30.1-7ubuntu3_amd64.deb
    pool/main/s/seabios/seabios_1.15.0-1_all.deb
    pool/main/g/glib2.0/libglib2.0-0_2.72.1-1_amd64.deb
    pool/main/p/pixman/libpixman-1-0_0.40.0-1build4_amd64.deb
    pool/main/libs/libslirp/libslirp0_4.6.1-1build1_amd64.deb
    pool/main/libs/libseccomp/libseccomp2_2.5.3-2ubuntu2_amd64.deb
    pool/main/liba/libaio/libaio1_0.3.112-13build1_amd64.deb
    pool/main/libf/libffi/libffi8_3.4.2-4_amd64.deb
    pool/main/p/pcre2/libpcre2-8-0_10.39-3build1_amd64.deb
    pool/main/libz/libzstd/libzstd1_1.4.8+dfsg-3build1_amd64.deb
    pool/main/n/nettle/libnettle8_3.7.3-1build2_amd64.deb
    pool/main/n/nettle/libhogweed6_3.7.3-1build2_amd64.deb
    pool/main/g/gmp/libgmp10_6.2.1+dfsg-3ubuntu1_amd64.deb
    pool/main/libi/libidn2/libidn2-0_2.3.2-2build1_amd64.deb
    pool/main/p/p11-kit/libp11-kit0_0.24.0-6build1_amd64.deb
    pool/main/libt/libtasn1-6/libtasn1-6_4.18.0-4ubuntu0.2_amd64.deb
    pool/main/libu/libunistring/libunistring2_1.0-1_amd64.deb
    pool/main/g/gnutls28/libgnutls30_3.7.3-4ubuntu1_amd64.deb
    pool/main/d/device-tree-compiler/libfdt1_1.6.1-1_amd64.deb
    pool/main/p/pmdk/libpmem1_1.11.1-3build1_amd64.deb
    pool/main/libu/liburing/liburing2_2.1-2build1_amd64.deb
    pool/main/n/ncurses/libncursesw6_6.3-2_amd64.deb
    pool/main/n/ncurses/libtinfo6_6.3-2_amd64.deb
    pool/main/n/numactl/libnuma1_2.0.14-3ubuntu2_amd64.deb
    pool/main/r/rdma-core/libibverbs1_39.0-1_amd64.deb
    pool/main/r/rdma-core/librdmacm1_39.0-1_amd64.deb
    pool/main/libn/libnl3/libnl-3-200_3.5.0-0.1_amd64.deb
    pool/main/libn/libnl3/libnl-route-3-200_3.5.0-0.1_amd64.deb
    pool/main/libj/libjpeg-turbo/libjpeg-turbo8_2.1.2-0ubuntu1_amd64.deb
    pool/main/libx/libxkbcommon/libxkbcommon0_1.4.0-1ubuntu1_amd64.deb
    pool/main/libd/libdrm/libdrm2_2.4.110-1ubuntu1_amd64.deb
    pool/main/libb/libbsd/libbsd0_0.11.5-1_amd64.deb
    pool/main/libm/libmd/libmd0_1.0.4-1build1_amd64.deb
    pool/main/f/fuse3/libfuse3-3_3.10.5-1build1_amd64.deb
    pool/main/n/ndctl/libndctl6_72.1-1_amd64.deb
    pool/main/n/ndctl/libdaxctl1_72.1-1_amd64.deb
    pool/main/libc/libcacard/libcacard0_2.8.0-3build2_amd64.deb
    pool/main/u/usbredir/libusbredirparser1_0.11.0-2build1_amd64.deb
    pool/main/libu/libusb-1.0/libusb-1.0-0_1.0.25-1ubuntu1_amd64.deb
    pool/main/libs/libssh/libssh-4_0.9.6-2build1_amd64.deb
    "
    # Mirrors carry slightly different package revisions; fall back to the archive
    # host if the first URL 404s (which yields an HTML error page, not a .deb).
    for p in $PKGS; do
        f="debs/$(basename "$p")"
        if [ -f "$f" ] && ! head -c 4 "$f" | grep -q "!<arch>"; then rm -f "$f"; fi
        if [ ! -f "$f" ]; then
            curl -sSL -o "$f" "$MIRROR/$p" || true
            if ! head -c 4 "$f" | grep -q "!<arch>"; then
                curl -sSL -o "$f" "http://archive.ubuntu.com/ubuntu/$p"
            fi
        fi
    done
    mkdir -p sysroot
    for d in debs/*.deb; do dpkg-deb -x "$d" sysroot 2>/dev/null || echo "WARN: unreadable $d"; done
fi

[ -f vmlinuz-virt ] || curl -sSLO "$ALPINE/vmlinuz-virt"

echo "sysroot: $CACHE/sysroot"
echo "kernel : $CACHE/vmlinuz-virt"
"$CACHE/sysroot/bin/busybox" | head -1