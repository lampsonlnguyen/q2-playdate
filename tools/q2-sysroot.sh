#!/bin/sh
# Build the Shanling Q2 sysroot for clang: glibc 2.28 and Linux headers
# from Debian buster's mipsel packages (the Q2 runs glibc 2.28), and the
# shared libraries from the firmware's own rootfs, which q2-playdate links
# against at run time (the Q2's are nan2008/FP64; Debian's are not).
#
# usage: tools/q2-sysroot.sh 'Q2 Firmware V1.36.zip' SYSROOT
# Needs curl, ar, tar, xz, unzip and unsquashfs.
set -eu
[ $# -eq 2 ] || { echo "usage: $0 FIRMWARE.zip SYSROOT" >&2; exit 2; }
zip=$1
mkdir -p "$2/lib"
out=$(cd "$2" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

while read -r sum deb; do
    curl -sSfL --retry 3 -o "$tmp/p.deb" "https://archive.debian.org/debian/pool/main/$deb"
    echo "$sum  $tmp/p.deb" | sha256sum -c --quiet
    (cd "$tmp" && ar x p.deb data.tar.xz && tar -xJf data.tar.xz -C "$out" ./usr/include && rm -f data.tar.xz)
done <<LIST
e28bac8637e98d78045f0fd05613ed2ab298fb1aa6387633b6d609119774d590 g/glibc/libc6-dev_2.28-10+deb10u1_mipsel.deb
5f6ca1c34bb326b38fa44838b1ed051c33a2591bf7bfa26276e54fc85c00427c l/linux/linux-libc-dev_4.19.249-2_mipsel.deb
LIST
# clang's -mnan=2008 asks for this stubs header; the list matches the legacy one.
gnu=$out/usr/include/mipsel-linux-gnu/gnu
cp "$gnu/stubs-o32_hard.h" "$gnu/stubs-o32_hard_2008.h"

update=$(unzip -Z1 "$zip" | grep '/update\.tar$' | head -n 1)
[ -n "$update" ] || { echo "no update.tar in $zip" >&2; exit 1; }
unzip -p "$zip" "$update" | tar -xO recovery-update/rootfs.squashfs > "$tmp/rootfs"
unsquashfs -q -n -d "$tmp/root" "$tmp/rootfs" lib usr/lib > /dev/null
for lib in lib/ld-linux-mipsn8.so.1 lib/libc.so.6 lib/libpthread.so.0 lib/libm.so.6 \
           lib/libdl.so.2 lib/librt.so.1 lib/libgcc_s.so.1; do
    cp -L "$tmp/root/$lib" "$out/lib/"
done
cd "$out/lib"
for pair in c:libc.so.6 m:libm.so.6 pthread:libpthread.so.0 dl:libdl.so.2 rt:librt.so.1 \
            gcc_s:libgcc_s.so.1; do
    ln -sf "${pair#*:}" "lib${pair%%:*}.so"
done
echo "Q2 sysroot: $out"
