#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the real thermal and fan drivers on QEMU's virtual ARM machine.
set -euo pipefail

if [[ $# != 2 ]]; then
	echo "Usage: $0 kernel-output static-arm64-busybox" >&2
	exit 2
fi
here=$(dirname "$(realpath "$0")")
root=$(realpath "$here/../../../..")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp "$here/fan-sim.c" "$work/"
echo 'obj-m := fan-sim.o' > "$work/Kbuild"
make -s -C "$root" O="$(realpath "$1")" M="$work" ARCH=arm64 \
	CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}" modules

args=(-cpu cortex-a72 -m 512 -smp 2 -nodefaults -display none -no-reboot)
qemu-system-aarch64 "${args[@]}" -machine virt,gic-version=3,dumpdtb="$work/virt.dtb"
# Both simulated devices inherit interrupt-parent from the QEMU root.
cpp -nostdinc -I "$root/include" -undef -D__DTS__ -x assembler-with-cpp "$here/fan-sim.dtso" |
	dtc -Wno-interrupts_property -I dts -O dtb -o "$work/fan.dtbo"
fdtoverlay -i "$work/virt.dtb" -o "$work/test.dtb" "$work/fan.dtbo"
"$1/usr/gen_init_cpio" -t 0 - <<EOF_LIST | gzip -n > "$work/test.cpio.gz"
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $(realpath "$2") 0755 0 0
slink /bin/sh busybox 0777 0 0
file /fan-sim.ko $work/fan-sim.ko 0644 0 0
file /init $here/test-fan 0755 0 0
EOF_LIST

timeout 120 qemu-system-aarch64 -icount shift=3,sleep=off "${args[@]}" -machine virt,gic-version=3 \
	-serial stdio -dtb "$work/test.dtb" -kernel "$1/arch/arm64/boot/Image" \
	-initrd "$work/test.cpio.gz" -append "console=ttyAMA0 panic=1" |
	tee "$work/console.log"
if grep -Eq 'WARNING:|BUG:|Oops:|Kernel panic' "$work/console.log"; then
	exit 1
fi
grep -q '^Monterey fan simulation passed' "$work/console.log"
