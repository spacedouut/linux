#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Leave every other IOMMU alone, especially the live bootloader display.
set -eu

if [ ! -d /sys/module/arm_smmu ]; then
	devices=/sys/bus/platform/devices
	[ -d "$devices/5100000.iommu" ] || exit 1
	for device in "$devices"/*.iommu; do
		[ "$device" = "$devices/5100000.iommu" ] && continue
		echo deferred > "$device/driver_override"
	done
	insmod /arm_smmu.ko
fi
for module in snd-soc-qcom-common pdr_interface apr snd-q6dsp-common q6core q6afe q6afe-dai \
	q6adm q6routing q6asm q6asm-dai cm7104 monterey; do
	name=$(echo "$module" | tr - _)
	[ -d "/sys/module/$name" ] || insmod "/$module.ko"
done

# Module registration alone can succeed when the codec failed to start.
if [ ! -c /dev/snd/pcmC0D0p ] || [ ! -c /dev/snd/pcmC0D1c ] || [ ! -c /dev/snd/controlC0 ]; then
	echo 'Missing playback or capture device. Check dmesg for audio firmware errors.' >&2
	exit 1
fi
