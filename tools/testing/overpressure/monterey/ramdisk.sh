#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Write an initramfs to stdout. No device or root privileges are needed.
set -euo pipefail

if [[ $# -lt 2 || $# -gt 3 || ( $# == 3 && $3 != --qemu ) ]]; then
	echo "Usage: $0 kernel-output static-arm64-busybox [--qemu]" >&2
	exit 2
fi

out=$(realpath "$1")
busybox=$(realpath "$2")
here=$(dirname "$(realpath "$0")")
if [[ -n ${GPU_VULKAN:-} ]]; then
	if [[ $GPU_VULKAN != /* ]]; then
		echo "Set GPU_VULKAN to an absolute ARM64 Vulkan test binary" >&2
		exit 1
	fi
	if [[ -z ${GPU_SYSROOT:-} ]]; then
		echo "Set GPU_SYSROOT when GPU_VULKAN is enabled" >&2
		exit 1
	fi
	if [[ ${3-} != --qemu && -z ${GPU_FIRMWARE:-} ]]; then
		echo "Set GPU_FIRMWARE for a headset Vulkan image" >&2
		exit 1
	fi
	if ! grep -qx CONFIG_MSM_GPUCC_8998=y "$out/.config"; then
		echo "GPU_VULKAN requires CONFIG_MSM_GPUCC_8998=y" >&2
		exit 1
	fi
fi
if ! file -Lb "$busybox" | grep -q 'ARM aarch64.*statically linked'; then
	echo "Expected a statically linked arm64 BusyBox" >&2
	exit 1
fi

# BusyBox reboot on the test image cannot pass a bootloader restart reason.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
tools=(return-to-fastboot check-speed display/show-eyes)
if grep -qx CONFIG_SND_SOC_MONTEREY=m "$out/.config" && [[ ${3-} != --qemu ]]; then
	root=$(realpath "${AUDIO_SYSROOT:?Set AUDIO_SYSROOT to the arm64 development sysroot}")
	lib=$root/usr/lib/aarch64-linux-gnu
	"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" --sysroot="$root" -B"$lib/" \
		-I"$root/usr/include/aarch64-linux-gnu" -I"$root/usr/include" \
		-Os -Wall -Wextra -Werror -s -static \
		"$here/test-audio.c" -lm -o "$work/test-audio"
	if grep -qx CONFIG_VIDEO_MONTEREY_CAMERAS=m "$out/.config"; then
		for tool in still quad-stream test-exposure; do
			"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" --sysroot="$root" -B"$lib/" \
				-I"$root/usr/include/aarch64-linux-gnu" -I"$root/usr/include" \
				-Os -Wall -Wextra -Werror -s -static \
				"$here/$tool.c" -o "$work/$tool"
		done
	fi
	if grep -qx CONFIG_OCULUS_SYNCBOSS=m "$out/.config"; then
		"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" --sysroot="$root" -B"$lib/" \
			-I"$root/usr/include/aarch64-linux-gnu" -I"$root/usr/include" \
			-Os -Wall -Werror -s -static "$here/test-touch.c" -o "$work/test-touch"
		kernel=$(realpath "$here/../../../..")
		mkdir -p "$work/include/linux/iio"
		cp "$kernel"/include/uapi/linux/iio/{events,types}.h "$work/include/linux/iio/"
		"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" --sysroot="$root" -B"$lib/" \
			-I"$work/include" -I"$root/usr/include/aarch64-linux-gnu" \
			-I"$root/usr/include" -Os -Wall -Werror -s -static \
			"$kernel"/tools/iio/{iio_event_monitor,iio_utils}.c \
			-o "$work/iio_event_monitor"
	fi
fi
if grep -qx CONFIG_OCULUS_SYNCBOSS=m "$out/.config" && [[ -n ${AUDIO_SYSROOT:-} ]]; then
	root=$(realpath "$AUDIO_SYSROOT")
	"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" --sysroot="$root" \
		-B"$root/usr/lib/aarch64-linux-gnu/" -I"$root/usr/include/aarch64-linux-gnu" \
		-I"$root/usr/include" -O2 -Wall -Werror -s -static \
		"$here/display/motion-view.c" -lm -o "$work/motion-view"
fi
if grep -qx CONFIG_MSM_GPUCC_8998=y "$out/.config" && [[ -n ${GPU_SYSROOT:-} ]]; then
	root=$(realpath "$GPU_SYSROOT")
	args=()
	if [[ ${3-} == --qemu || -z ${GPU_VULKAN:-} ]]; then
		lib=$root/usr/lib/aarch64-linux-gnu
		"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" --sysroot="$root" -B"$lib/" \
			-I"$root/usr/include/aarch64-linux-gnu" -I"$root/usr/include/libdrm" \
			-I"$root/usr/include" -O2 -Wall -Werror "$here/display/gpu-eyes.c" \
			-L"$lib" -Wl,-rpath-link,"$lib" -lgbm -lEGL -lGLESv2 -o "$work/gpu-eyes"
		args+=("$work/gpu-eyes")
	fi
	if [[ ${3-} == --qemu || -z ${GPU_FIRMWARE:-} ]]; then
		args+=(--simulate)
	else
		args+=(--firmware "$GPU_FIRMWARE")
	fi
	if [[ -n ${GPU_VULKAN:-} ]]; then
		args+=(--vulkan "$GPU_VULKAN")
		tools+=(vulkan/show)
	fi
	"$here/display/gpu-files.py" "$root" "${args[@]}" > "$work/gpu.list"
fi
if grep -qx CONFIG_DRM_MSM_DPU=y "$out/.config"; then
	tools+=(display/cycle-panels)
fi
if [[ ${3-} == --qemu ]] && grep -qx CONFIG_CHARGER_MONTEREY=m "$out/.config"; then
	tools+=(test-charging)
fi
for tool in "${tools[@]}"; do
	"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -Os -static -nostdlib -no-pie -s \
		-fno-asynchronous-unwind-tables -fno-stack-protector \
		-I"$here/../../../include/nolibc" "$here/$tool.c" -o "$work/${tool##*/}"
done

{
	cat <<EOF_LIST
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /etc 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $busybox 0755 0 0
slink /bin/sh busybox 0777 0 0
file /init $here/init 0755 0 0
file /bin/return-to-fastboot $work/return-to-fastboot 0755 0 0
file /bin/show-eyes $work/show-eyes 0755 0 0
file /bin/check-speed $work/check-speed 0755 0 0
file /bin/stress-cpu $here/stress-cpu 0755 0 0
file /bin/stress-common $here/stress-common 0644 0 0
file /bin/check-cooling $here/check-cooling 0755 0 0
file /bin/test-suspend $here/test-suspend.sh 0755 0 0
file /bin/check-battery $here/check-battery 0755 0 0
file /bin/check-ipd $here/check-ipd.sh 0755 0 0
EOF_LIST
	if grep -qx CONFIG_CHARGER_MONTEREY=m "$out/.config"; then
		echo "file /qcom-spmi-rradc.ko $out/drivers/iio/adc/qcom-spmi-rradc.ko 0644 0 0"
		echo "file /monterey_charger.ko $out/drivers/power/supply/monterey_charger.ko 0644 0 0"
	fi
	if [[ -n ${IPD_CAL:-} && ${3-} != --qemu ]]; then
		cal=$(realpath "$IPD_CAL")
		echo "dir /etc/ipd 0700 0 0"
		for key in IPD_MIN IPD_MAX IAD_MIN IAD_MAX; do
			if [[ ! -f $cal/$key || -L $cal/$key || ! -s $cal/$key ||
			      $(stat -c %s "$cal/$key") -gt 32 ]]; then
				echo "Missing or invalid IPD calibration file $key" >&2
				exit 1
			fi
			echo "file /etc/ipd/$key $cal/$key 0400 0 0"
		done
	fi
	if [[ ${MONTEREY_READER:-0} == 1 ]]; then
		echo "file /bin/read-system $here/read-system 0755 0 0"
		echo "file /bin/reader-usb $here/reader-usb 0755 0 0"
	fi
	if [[ -f $work/gpu.list ]]; then
		echo "dir /tmp 1777 0 0"
		if [[ -x $work/show ]]; then
			echo "file /bin/vk-show $work/show 0755 0 0"
		fi
		if [[ -x $work/gpu-eyes ]]; then
			echo "file /bin/stress-gpu $here/stress-gpu 0755 0 0"
		fi
		cat "$work/gpu.list"
	fi
	if [[ -x $work/cycle-panels ]]; then
		echo "file /bin/cycle-panels $work/cycle-panels 0755 0 0"
		if grep -qx CONFIG_ARM_SMMU=m "$out/.config" && grep -qx CONFIG_DRM_MSM=m "$out/.config"; then
			echo "file /bin/load-panels $here/load-panels 0755 0 0"
			echo "file /bin/set-brightness $here/set-brightness 0755 0 0"
		fi
	fi
	if grep -qx CONFIG_DRM_MSM=m "$out/.config"; then
		echo "dir /display 0755 0 0"
		# The audio DSP selects a built-in MDT loader on the combined board.
		if grep -qx CONFIG_QCOM_MDT_LOADER=m "$out/.config"; then
			echo "file /display/mdt_loader.ko $out/drivers/soc/qcom/mdt_loader.ko 0644 0 0"
		fi
		for module in soc/qcom/ubwc_config gpu/drm/{drm_exec,drm_gpuvm,scheduler/gpu-sched,msm/msm}; do
			echo "file /display/${module##*/}.ko $out/drivers/$module.ko 0644 0 0"
		done
	fi
	if grep -qx CONFIG_ARM_SMMU=m "$out/.config"; then
		echo "file /arm_smmu.ko $out/drivers/iommu/arm/arm-smmu/arm_smmu.ko 0644 0 0"
	fi
	if grep -qx CONFIG_SND_SOC_MONTEREY=m "$out/.config" && [[ ${3-} != --qemu ]]; then
		fw=$(realpath "${AUDIO_FIRMWARE:?Set AUDIO_FIRMWARE to the private directory}")
		echo "file /bin/test-audio $work/test-audio 0755 0 0"
		echo "file /bin/load-audio $here/load-audio.sh 0755 0 0"
		echo "file /pdr_interface.ko $out/drivers/soc/qcom/pdr_interface.ko 0644 0 0"
		echo "file /apr.ko $out/drivers/soc/qcom/apr.ko 0644 0 0"
		for module in snd-q6dsp-common q6core q6afe q6afe-dai q6adm \
			q6routing q6asm q6asm-dai; do
			echo "file /$module.ko $out/sound/soc/qcom/qdsp6/$module.ko 0644 0 0"
		done
		for mod in qcom/snd-soc-qcom-common codecs/cm7104 qcom/monterey; do
			echo "file /${mod##*/}.ko $out/sound/soc/$mod.ko 0644 0 0"
		done
		for dir in /lib /lib/firmware /lib/firmware/qcom /lib/firmware/qcom/monterey; do
			echo "dir $dir 0755 0 0"
		done
		for file in adsp.mdt adsp.b{00,01,02,03,04,05,06,08,09,11}; do
			echo "file /lib/firmware/qcom/monterey/$file $fw/$file 0400 0 0"
		done
		echo "file /lib/firmware/CM710X.bin $fw/CM710X.bin 0400 0 0"
	fi
	if grep -qx CONFIG_OCULUS_SYNCBOSS=m "$out/.config"; then
		if [[ -x $work/motion-view ]]; then
			echo "file /bin/motion-view $work/motion-view 0755 0 0"
			echo "file /bin/test-motion $here/test-motion 0755 0 0"
		fi
		if grep -qx CONFIG_VIDEO_MONTEREY_CAMERAS=m "$out/.config"; then
			if [[ -x $work/still ]]; then
				for tool in still quad-stream test-exposure; do
					echo "file /bin/$tool $work/$tool 0755 0 0"
				done
				for tool in test-camera-timing load-cameras; do
					echo "file /bin/$tool $here/$tool.sh 0755 0 0"
				done
			fi
			mod=$out/drivers/media/platform/oculus/monterey-cameras.ko
			echo "file /monterey-cameras.ko $mod 0644 0 0"
		fi
		module=$out/drivers/iio/imu/oculus-syncboss.ko
		echo "file /oculus-syncboss.ko $module 0644 0 0"
		if [[ ${3-} != --qemu ]]; then
			echo "file /bin/test-touch $work/test-touch 0755 0 0"
			echo "file /bin/iio_event_monitor $work/iio_event_monitor 0755 0 0"
			cal=$(realpath "${PROX_CAL:?Set PROX_CAL to the target calibration directory}")
			for key in CAL_VERSION THDH THDL CANC; do
				file=PROX_PS_$key
				echo "file /lib/firmware/$file $cal/$file 0400 0 0"
			done
		fi
	fi
	if grep -qx CONFIG_ATH10K_SNOC=m "$out/.config"; then
		echo "dir /radio 0755 0 0"
		echo "file /bin/load-radio $here/load-radio.sh 0755 0 0"
		for module in power/sequencing/pwrseq-core bluetooth/{btqca,hci_uart} \
			soc/qcom/{mdt_loader,qcom_pdr_msg,qcom_pd_mapper,rmtfs_mem} \
			remoteproc/{qcom_pil_info,qcom_common,qcom_q6v5,qcom_q6v5_mss} \
			net/wireless/ath/ath10k/ath10k_snoc; do
			name=${module##*/}
			echo "file /radio/${name//-/_}.ko $out/drivers/$module.ko 0644 0 0"
		done
		echo "dir /lib 0755 0 0"
		if [[ -n ${RADIO_SYSROOT:-} ]]; then
			root=$(realpath "$RADIO_SYSROOT")
			echo "file /bin/btmgmt $root/usr/bin/btmgmt 0755 0 0"
			if [[ -x $root/usr/bin/dbus-daemon ]]; then
				echo "file /etc/monterey-bus.conf $here/monterey-bus.conf 0644 0 0"
				echo "file /bin/start-bluetooth $here/start-bluetooth.sh 0755 0 0"
				for tool in bluetoothctl dbus-daemon dbus-send dbus-uuidgen; do
					echo "file /bin/$tool $root/usr/bin/$tool 0755 0 0"
				done
				daemon=$root/usr/libexec/bluetooth/bluetoothd
				echo "file /bin/bluetoothd $daemon 0755 0 0"
				libdir=$root/usr/lib/aarch64-linux-gnu
				for lib in libglib-2.0.so.0 libpcre2-8.so.0 libatomic.so.1 \
					libdw.so.1 libelf.so.1 libasound.so.2 liblzma.so.5 \
					libbz2.so.1.0 libexpat.so.1 libapparmor.so.1 \
					libselinux.so.1 libaudit.so.1 libcap-ng.so.0; do
					echo "file /lib/$lib $libdir/$lib 0755 0 0"
				done
			fi
			echo "file /bin/start-wifi $here/start-wifi.sh 0755 0 0"
			for tool in iw wpa_supplicant wpa_cli; do
				echo "file /bin/$tool $root/usr/sbin/$tool 0755 0 0"
			done
			echo "dir /tmp 1777 0 0"
			for tool in qrtr-lookup tqftpserv rmtfs diag-router; do
				echo "file /bin/$tool $root/usr/bin/$tool 0755 0 0"
			done
			for lib in ld-linux-aarch64.so.1 libc.so.6 libreadline.so.8 libtinfo.so.6 \
				libnl-3.so.200 libnl-genl-3.so.200 libqrtr.so.1 libzstd.so.1 \
				libudev.so.1 libnl-route-3.so.200 libm.so.6 libpcsclite.so.1 \
				libssl.so.3 libcrypto.so.3 \
				libdbus-1.so.3 libsystemd.so.0 libz.so.1; do
				echo "file /lib/$lib $root/usr/lib/aarch64-linux-gnu/$lib 0755 0 0"
			done
		fi
		if [[ ${3-} != --qemu && -n ${RADIO_FIRMWARE:-} ]]; then
			"$here/radio-files.py" "$RADIO_FIRMWARE"
		fi
	fi
	if [[ ${3-} == --qemu ]]; then
		if [[ -x $work/test-charging ]]; then
			echo "file /test-charging $work/test-charging 0755 0 0"
		fi
		echo "file /test-usb $here/test-usb 0755 0 0"
		echo "file /test-ipd $here/test-ipd.sh 0755 0 0"
		echo "file /dummy_hcd.ko $out/drivers/usb/gadget/udc/dummy_hcd.ko 0644 0 0"
		echo "file /cdc-acm.ko $out/drivers/usb/class/cdc-acm.ko 0644 0 0"
	fi
} | "$out/usr/gen_init_cpio" -t 0 - | gzip -n
