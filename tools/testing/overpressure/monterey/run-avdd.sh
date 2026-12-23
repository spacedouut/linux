#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the real regulator and IRQ paths on QEMU's virtual ARM machine.
set -euo pipefail

if [[ $# != 2 ]]; then
	echo "Usage: $0 kernel-output static-arm64-busybox" >&2
	exit 2
fi
here=$(dirname "$(realpath "$0")")
root=$(realpath "$here/../../../..")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for option in GPIO_SIM REGULATOR_USERSPACE_CONSUMER REGULATOR_OCULUS_MONTEREY_AVDD; do
	grep -qx "CONFIG_$option=y" "$1/.config" || { echo "Need CONFIG_$option=y"; exit 1; }
done

args=(-cpu cortex-a72 -m 512 -smp 2 -nodefaults -display none -no-reboot)
qemu-system-aarch64 "${args[@]}" -machine virt,gic-version=3,dumpdtb="$work/virt.dtb"
cpp -nostdinc -I "$root/include" -undef -D__DTS__ -x assembler-with-cpp "$here/avdd-sim.dtso" |
	dtc -I dts -O dtb -o "$work/avdd.dtbo"
fdtoverlay -i "$work/virt.dtb" -o "$work/test.dtb" "$work/avdd.dtbo"
"$1/usr/gen_init_cpio" -t 0 - <<EOF_LIST | gzip -n > "$work/test.cpio.gz"
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $(realpath "$2") 0755 0 0
slink /bin/sh busybox 0777 0 0
file /init $here/avdd-test 0755 0 0
EOF_LIST

timeout 45 qemu-system-aarch64 "${args[@]}" -machine virt,gic-version=3 \
	-serial stdio -dtb "$work/test.dtb" -kernel "$1/arch/arm64/boot/Image" \
	-initrd "$work/test.cpio.gz" -append "console=ttyAMA0 panic=1" |
	tee "$work/console.log"
grep -q '^Monterey AVDD simulation passed' "$work/console.log"
