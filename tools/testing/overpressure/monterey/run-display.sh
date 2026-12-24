#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# No hardware, cross-built GPU libraries or root access needed.
set -euo pipefail

if [[ $# != 2 ]]; then
	echo "Usage: $0 kernel-output static-arm64-busybox" >&2
	exit 2
fi
out=$(realpath "$1")
here=$(dirname "$(realpath "$0")")
root=$(realpath "$here/../../../..")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for option in GPIO_SIM DRM_PANEL_SAMSUNG_LIGHTMAN DRM_VIRTIO_GPU VIRTIO_MMIO \
	V4L2_ASYNC VIDEO_V4L2_SUBDEV_API; do
	grep -qx "CONFIG_$option=y" "$out/.config" || { echo "Need CONFIG_$option=y"; exit 1; }
done

cp "$here/display/"{Makefile,mock-dsi.c,mock-syncboss.c} "$work"
cp "$root/drivers/media/platform/oculus/monterey-cameras.c" "$work"
make -C "$out" M="$work" W=1 modules
"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -Os -static -nostdlib -no-pie -s \
	-Wall -Werror -fno-asynchronous-unwind-tables -fno-stack-protector \
	-I"$root/tools/include/nolibc" "$here/display/scanout.c" -o "$work/scanout"

args=(-machine "virt,gic-version=3" -cpu cortex-a72 -m 512 -smp 2 -nodefaults -display none
      -no-reboot -global virtio-mmio.force-legacy=false
      -device "virtio-gpu-device,id=left,bus=virtio-mmio-bus.0,xres=1440,yres=1600"
      -device "virtio-gpu-device,id=right,bus=virtio-mmio-bus.1,xres=1440,yres=1600")
qemu-system-aarch64 "${args[@]}" -machine dumpdtb="$work/virt.dtb"
cpp -nostdinc -I "$root/include" -undef -D__DTS__ -x assembler-with-cpp \
	"$here/display/display.dtso" |
	dtc -I dts -O dtb -o "$work/display.dtbo"
fdtoverlay -i "$work/virt.dtb" -o "$work/test.dtb" "$work/display.dtbo"
"$out/usr/gen_init_cpio" -t 0 - <<EOF_LIST | gzip -n > "$work/test.cpio.gz"
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $(realpath "$2") 0755 0 0
file /bin/set-brightness $here/set-brightness 0755 0 0
slink /bin/sh busybox 0777 0 0
file /init $here/display/init 0755 0 0
file /scanout $work/scanout 0755 0 0
file /mock-dsi.ko $work/mock-dsi.ko 0644 0 0
file /mock-cameras.ko $work/mock-cameras.ko 0644 0 0
EOF_LIST

for state in cold handoff; do
	if [[ $state == handoff ]]; then
		# Model an already powered parent, as on the board with L18 on.
		for supply in bob vdd avdd vddio vci; do
			fdtput "$work/test.dtb" "/regulator-$supply" regulator-boot-on
		done
		cp "$out/display.log" "$out/display-cold.log"
	fi
	timeout 60 "$here/display/capture.py" "$out" "$work" qemu-system-aarch64 "${args[@]}" \
		-serial stdio -dtb "$work/test.dtb" -kernel "$out/arch/arm64/boot/Image" \
		-initrd "$work/test.cpio.gz" -append "console=ttyAMA0 panic=1"
	"$here/check-panel.py" --log "$out/display.log"
done
grep -q 'PASS boot supplies claimed' "$out/display.log"
