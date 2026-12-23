#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the same read-only path on a disposable, writable virtual disk.
set -euo pipefail
here=$(dirname "$(realpath "$0")")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
case ${3:-system_b} in
	system_b) label=system_b; expected=libsyncboss.so; source=System ;;
	calibration) label=private; expected=camera_calibration_v2.json; source=Calibration ;;
	*) exit 2 ;;
esac
mkdir -p "$work/tree/system/vendor/lib64" "$work/tree/calibration/online"
echo fixture > "$work/tree/calibration/camera_calibration_v2.json"
echo excluded > "$work/tree/calibration/online/camera_calibration_v2.json"
echo fixture > "$work/tree/system/vendor/lib64/libsyncboss.so"
# A different file and a symlink with an allowed name must not be sent.
echo excluded > "$work/tree/system/vendor/lib64/unrelated.so"
ln -s unrelated.so "$work/tree/system/vendor/lib64/libqcamerahal.so"
truncate -s 64M "$work/disk"
printf 'label: gpt\nstart=2048, size=98304, name="%s"\n' "$label" | sfdisk -q "$work/disk"
mkfs.ext4 -q -F -b 4096 -d "$work/tree" -E offset=1048576 "$work/disk" 12288
cp "$work/disk" "$work/before"
MONTEREY_READER=1 "$here/ramdisk.sh" "$1" "$2" --qemu >"$work/reader.gz"
timeout 75 qemu-system-aarch64 -machine virt,gic-version=3 -cpu cortex-a72 \
	-m 512 -smp 2 -nodefaults -display none -serial stdio -no-reboot \
	-kernel "$1/arch/arm64/boot/Image" -initrd "$work/reader.gz" \
	-drive "if=none,id=system,file=$work/disk,format=raw" \
	-device virtio-blk-device,drive=system \
	-append "console=ttyAMA0 panic=1 monterey.system=${3:-system_b}" | tee "$work/log"
grep -q "^$label is read-only" "$work/log"
grep -q "^Copied $expected to RAM" "$work/log"
grep -q "^$source unmounted" "$work/log"
grep -q '^Monterey USB loopback passed' "$work/log"
cmp "$work/before" "$work/disk"
echo 'Read-only system test passed, disk unchanged'
