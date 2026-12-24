#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Prepare an idle camera test image. Capture begins only on STREAMON.
set -eu

devices=/sys/bus/platform/devices
if [ ! -d "$devices/ca00020.camss" ] || [ ! -d "$devices/cd00000.iommu" ]; then
	echo "Boot the Samsung PVT camera test image first" >&2
	exit 1
fi
if [ -e /proc/device-tree/soc@0/display-subsystem@c900000/iommu-defer-attach ] &&
   [ ! -e /display-ready ]; then
	echo "Display handoff incomplete. Check dmesg." >&2
	exit 1
fi
# Bind only multimedia memory, leaving USB and the other devices alone.
if [ ! -d /sys/module/arm_smmu ]; then
	for device in "$devices"/*.iommu; do
		[ "$device" = "$devices/cd00000.iommu" ] && continue
		echo deferred > "$device/driver_override"
	done
	insmod /arm_smmu.ko
fi
if [ "${1:-}" = --memory-only ]; then
	exit 0
fi
if [ ! -L "$devices/ca00020.camss/iommu_group" ]; then
	echo "Camera memory translation missing. Reboot the camera image." >&2
	exit 1
fi
[ -d /sys/module/oculus_syncboss ] || insmod /oculus-syncboss.ko
[ -d /sys/module/monterey_cameras ] || insmod /monterey-cameras.ko

for _ in 1 2 3 4 5; do
	[ -c /dev/media0 ] && [ -c /dev/video0 ] && exit 0
	sleep 1
done
echo "Camera receiver did not appear. Check dmesg on a fresh camera boot." >&2
exit 1
