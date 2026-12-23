#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run the simultaneous display commits and vblank checks on a two-head VKMS device.
set -euo pipefail
if [[ $# != 2 ]]; then
	echo "Usage: $0 kernel-output static-arm64-busybox" >&2
	exit 2
fi
here=$(dirname "$(realpath "$0")")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -Os -static -nostdlib -no-pie -s \
	-Wall -Werror -DTEST_VKMS -fno-asynchronous-unwind-tables -fno-stack-protector \
	-I"$here/../../../include/nolibc" "$here/display/cycle-panels.c" -o "$work/cycle-panels"
"$1/usr/gen_init_cpio" -t 0 - <<EOF_LIST | gzip -n > "$work/test.cpio.gz"
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $(realpath "$2") 0755 0 0
slink /bin/sh busybox 0777 0 0
file /init $here/display/cycle-init 0755 0 0
file /cycle-panels $work/cycle-panels 0755 0 0
file /vkms.ko $1/drivers/gpu/drm/vkms/vkms.ko 0644 0 0
EOF_LIST
timeout 60 qemu-system-aarch64 -machine virt,gic-version=3 -cpu cortex-a72 \
	-m 512 -smp 2 -nodefaults -display none -serial stdio -no-reboot \
	-kernel "$1/arch/arm64/boot/Image" -initrd "$work/test.cpio.gz" \
	-append "console=ttyAMA0 panic=1" | tee "$work/console.log"
grep -q '^Both display cycles passed' "$work/console.log"
