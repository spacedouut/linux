#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the temporary Android v0 image for a Samsung Quest 1. No device I/O.
set -euo pipefail
if [[ $# != 3 ]]; then
	echo "Usage: $0 kernel-output board output.img" >&2
	echo "Boards: pvt-sdc, pvt-b-sdc, pvt-sdc-panels, pvt-sdc-gpu," >&2
	echo "        pvt-sdc-charging, pvt-sdc-radios, pvt-sdc-audio, pvt-sdc-sensors," >&2
	echo "        pvt-sdc-cameras, pvt-sdc-vision, pvt-sdc-reader-{a,b,calibration}" >&2
	exit 2
fi
here=$(dirname "$(realpath "$0")")
boot="$1/arch/arm64/boot"
dtb="$boot/dts/qcom/msm8998-oculus-monterey"
# A camera archive must match the kernel and its display handoff path.
check_archive_file()
{
	gzip -dc "$ramdisk" | cpio -i --quiet --to-stdout "$1" | cmp - "$2"
}

ramdisk="$1/monterey.cpio.gz"
timed_return=0
case "$2" in
	pvt-sdc|pvt-sdc-vision|pvt-sdc-audio|pvt-sdc-charging)
		timed_return=${MONTEREY_TIMED_RETURN:-0} ;;
esac
# The QEMU init path skips the return timer.
if [[ $2 == pvt-sdc-charging || $2 == pvt-sdc-audio || $timed_return == 1 ]] &&
   gzip -dc "$ramdisk" | cpio -it --quiet | grep -x test-usb; then
	echo "Refusing QEMU archive on the headset" >&2
	exit 1
fi
case "$2" in
	pvt-sdc) dtb="$dtb-pvt-sdc.dtb"; args=(--pvt-sdc) ;;
	pvt-sdc-charging)
		dtb="$dtb-$2.dtb"
		args=(--pvt-sdc --charging)
		grep -qx CONFIG_CHARGER_MONTEREY=m "$1/.config" || exit 1
		grep -qx CONFIG_QCOM_SPMI_RRADC=m "$1/.config" || exit 1
		check_archive_file init "$here/init"
		check_archive_file monterey_charger.ko "$1/drivers/power/supply/monterey_charger.ko"
		check_archive_file qcom-spmi-rradc.ko "$1/drivers/iio/adc/qcom-spmi-rradc.ko"
		;;
	pvt-b-sdc) dtb="$dtb.dtb"; args=() ;;
	pvt-sdc-reader-a|pvt-sdc-reader-b|pvt-sdc-reader-calibration)
		dtb="$dtb-pvt-sdc-reader.dtb"
		args=(--pvt-sdc --reader)
		for option in SCSI_UFS_QCOM PHY_QCOM_QMP_UFS BLK_DEV_SD EFI_PARTITION EXT4_FS; do
			grep -qx "CONFIG_$option=y" "$1/.config" || exit 1
		done
		if gzip -dc "$1/monterey.cpio.gz" | cpio -it --quiet | grep -x test-usb; then
			echo "Refusing QEMU archive on the headset" >&2
			exit 1
		fi
		for tool in read-system reader-usb; do
			gzip -dc "$1/monterey.cpio.gz" |
				cpio -i --quiet --to-stdout "bin/$tool" | cmp - "$here/$tool"
		done
		gzip -dc "$1/monterey.cpio.gz" |
			cpio -i --quiet --to-stdout init | cmp - "$here/init"
		;;
	pvt-sdc-audio|pvt-sdc-sensors|pvt-sdc-cameras|pvt-sdc-vision)
		dtb="$dtb-$2.dtb"
		args=(--pvt-sdc --audio)
		if [[ $2 == pvt-sdc-cameras || $2 == pvt-sdc-vision ]]; then
			grep -qx CONFIG_VIDEO_MONTEREY_CAMERAS=m "$1/.config" || exit 1
			check_archive_file init "$here/init"
			check_archive_file bin/load-cameras "$here/load-cameras.sh"
			check_archive_file monterey-cameras.ko \
				"$1/drivers/media/platform/oculus/monterey-cameras.ko"
			args+=(--cameras)
			if [[ $2 == pvt-sdc-vision ]]; then
				grep -qx CONFIG_DRM_MSM=m "$1/.config" || exit 1
				check_archive_file bin/load-panels "$here/load-panels"
				check_archive_file display/msm.ko "$1/drivers/gpu/drm/msm/msm.ko"
				args+=(--panels)
			elif gzip -dc "$ramdisk" | cpio -it --quiet | grep -x bin/load-panels; then
				echo "Use pvt-sdc-vision with a native display archive" >&2
				exit 1
			fi
		fi
		if [[ $2 != pvt-sdc-audio ]]; then
			grep -qx CONFIG_OCULUS_SYNCBOSS=m "$1/.config" || exit 1
			args+=(--sensors)
		fi
		grep -qx CONFIG_SND_SOC_MONTEREY=m "$1/.config" || exit 1
		grep -qx CONFIG_QCOM_APR=m "$1/.config" || exit 1
		grep -qx CONFIG_ARM_SMMU=m "$1/.config" || exit 1
		;;
	pvt-sdc-radios)
		dtb="$dtb-$2.dtb"
		args=(--pvt-sdc --radios)
		for option in BT_HCIUART ATH10K_SNOC QCOM_Q6V5_MSS ARM_SMMU; do
			grep -qx "CONFIG_$option=m" "$1/.config" || exit 1
		done
		;;
	pvt-sdc-panels|pvt-sdc-gpu)
		dtb="$dtb-$2.dtb"
		args=(--pvt-sdc --panels)
		if [[ $2 == pvt-sdc-gpu ]]; then
			args+=(--gpu)
			grep -qx CONFIG_MSM_GPUCC_8998=y "$1/.config" || exit 1
			grep -qx CONFIG_QCOM_CPR3_GFX=y "$1/.config" || exit 1
			grep -qx CONFIG_DEVFREQ_THERMAL=y "$1/.config" || exit 1
		fi
		;;
	*) echo "Unknown board revision" >&2; exit 2 ;;
esac
case "$2" in
	pvt-sdc-panels|pvt-sdc-gpu|pvt-sdc-vision)
		for option in DRM_MSM_DPU DRM_MSM_DSI DRM_MSM_DSI_10NM_PHY DRM_PANEL_SAMSUNG_LIGHTMAN; do
			grep -qx "CONFIG_$option=y" "$1/.config" || { echo "Need CONFIG_$option=y"; exit 1; }
		done
		for option in ARM_SMMU_QCOM DRM_MSM; do
			grep -Eq "^CONFIG_$option=[ym]$" "$1/.config" || { echo "Need CONFIG_$option"; exit 1; }
		done
		;;
esac
"$here/check-board.py" "${args[@]}" "$dtb"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# Patch only the private copy. The two radios use opposite byte orders.
if [[ $2 == pvt-sdc-radios && -n ${RADIO_BT_ADDRESS:-}${RADIO_WIFI_ADDRESS:-} ]]; then
	umask 077
	python3 - "$dtb" "$work/radios.dtb" "${RADIO_BT_ADDRESS:-}" "${RADIO_WIFI_ADDRESS:-}" <<'PY_ADDR'
from pathlib import Path
import re
import sys

import libfdt


def address(path, radio):
    value = Path(path).read_text().strip()
    if not re.fullmatch(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", value):
        sys.exit(f"Expected the test headset's {radio} address")
    raw = bytes.fromhex(value.replace(":", ""))
    if len(set(raw)) == 1 or raw == bytes.fromhex("020000000000"):
        sys.exit(f"Refusing a placeholder {radio} address")
    return raw


source, dest, bt, wifi = sys.argv[1:]
tree = libfdt.Fdt(Path(source).read_bytes())
tree.resize(tree.totalsize() + 256)
if bt:
    node = tree.path_offset("/soc@0/serial@c171000/bluetooth")
    tree.setprop(node, "local-bd-address", address(bt, "Bluetooth")[::-1])
if wifi:
    raw = address(wifi, "Wi-Fi")
    if raw[0] & 3:
        sys.exit("Expected a globally assigned unicast Wi-Fi address")
    node = tree.path_offset("/soc@0/wifi@18800000")
    tree.setprop(node, "local-mac-address", raw)
tree.pack()
Path(dest).write_bytes(tree.as_bytearray())
PY_ADDR
	dtb="$work/radios.dtb"
fi
gzip -dc "$boot/Image.gz" | cmp - "$boot/Image"
gzip -t "$1/monterey.cpio.gz"
cat "$boot/Image.gz" "$dtb" > "$work/kernel"
# Keep the Android boot metadata used by the working Quest 1 build.
cmdline="androidboot.configfs=true androidboot.hardware=monterey"
cmdline+=" bootver=1596585601 cursysver=1596585601 minsysver=1 buildvariant=user"
cmdline+=" rdinit=/init clk_ignore_unused pd_ignore_unused regulator_ignore_unused loglevel=7"
if [[ $timed_return == 1 ]]; then
	check_archive_file init "$here/init"
	cmdline+=" monterey.timed_return=1"
elif [[ $2 == pvt-sdc-reader-calibration ]]; then
	cmdline+=" monterey.system=calibration"
elif [[ $2 == pvt-sdc-reader-? ]]; then
	cmdline+=" monterey.system=system_${2##*-}"
fi
if [[ $2 == pvt-sdc-audio ]]; then
	check_archive_file init "$here/init"
	check_archive_file bin/load-audio "$here/load-audio.sh"
	for module in q6core q6afe q6adm q6asm; do
		check_archive_file "$module.ko" "$1/sound/soc/qcom/qdsp6/$module.ko"
	done
	cmdline+=" monterey.audio=1 printk.time=1"
fi
mkbootimg --header_version 0 --base 0 --pagesize 4096 \
	--kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
	--second_offset 0xf00000 --tags_offset 0x100 \
	--os_version 10.0.0 --os_patch_level 2024-07 \
	--cmdline "$cmdline" \
	--kernel "$work/kernel" --ramdisk "$1/monterey.cpio.gz" \
	--output "$work/boot.img"
# Use the same AVB 1.0 development signature as the tested 4.4 builder.
magiskboot sign "$work/boot.img"
magiskboot verify "$work/boot.img"
unpack_bootimg --boot_img "$work/boot.img" --out "$work/check"
cmp "$work/kernel" "$work/check/kernel"
cmp "$1/monterey.cpio.gz" "$work/check/ramdisk"
if [[ -e "$3" ]]; then
	echo "Output already exists" >&2
	exit 1
fi
cp "$work/boot.img" "$3"
cmp "$work/boot.img" "$3"
