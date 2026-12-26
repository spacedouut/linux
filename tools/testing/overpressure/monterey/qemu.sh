#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the initramfs interfaces on QEMU virt. No physical USB or disk.
set -euo pipefail
build=${1:?usage: qemu.sh BUILD_DIR STATIC_ARM64_BUSYBOX}
busybox=${2:?provide a static arm64 BusyBox}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

cat > "$tmp/init" <<'INIT'
#!/bin/busybox sh
set -eu
bb=/bin/busybox
$bb mount -t proc none /proc
$bb mount -t sysfs none /sys
$bb mount -t devtmpfs none /dev
$bb mount -t configfs none /sys/kernel/config
$bb mkdir /sys/kernel/config/usb_gadget/g1
cd /sys/kernel/config/usb_gadget/g1
echo 0x1d6b > idVendor
echo 0x0104 > idProduct
$bb mkdir functions/ncm.usb0 functions/acm.GS0 configs/c.1
$bb ln -s functions/ncm.usb0 configs/c.1/
$bb ln -s functions/acm.GS0 configs/c.1/
echo "Monterey: $($bb uname -r) initramfs and NCM+ACM configuration OK"
$bb poweroff -f
INIT
cat > "$tmp/contents" <<LIST
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
dir /bin 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $busybox 0755 0 0
file /init $tmp/init 0755 0 0
LIST
"$build/usr/gen_init_cpio" -t 0 "$tmp/contents" | gzip -n > "$tmp/initramfs.gz"
timeout 60 qemu-system-aarch64 -machine virt,gic-version=3 -cpu cortex-a72 \
	-m 512 -smp 2 -nodefaults -display none -serial stdio -no-reboot \
	-kernel "$build/arch/arm64/boot/Image" -initrd "$tmp/initramfs.gz" \
	-append 'console=ttyAMA0 panic=-1' | tee "$tmp/log"
release=$(cat "$build/include/config/kernel.release")
grep -Fq "Monterey: $release initramfs and NCM+ACM configuration OK" "$tmp/log"
grep -Fq "reboot: Power down" "$tmp/log"
