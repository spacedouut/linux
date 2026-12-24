#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the USB serial shell without attaching any host devices.
set -euo pipefail
if [[ $# != 2 ]]; then
	echo "Usage: $0 kernel-output static-arm64-busybox" >&2
	exit 2
fi
here=$(dirname "$(realpath "$0")")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$here/ramdisk.sh" "$1" "$2" --qemu > "$work/test.cpio.gz"
timeout 60 qemu-system-aarch64 -machine virt,gic-version=3 -cpu cortex-a72 \
	-m 512 -smp 2 -nodefaults -display none -serial stdio -no-reboot \
	-kernel "$1/arch/arm64/boot/Image" -initrd "$work/test.cpio.gz" \
	-append "console=ttyAMA0 panic=1" | tee "$work/console.log"
grep -q '^Wrong board, reservation or display owner' "$work/console.log"
for cpu in 0 1; do
	grep -Eq "^CPU$cpu: [1-9][0-9]* MHz" "$work/console.log"
done
grep -Eq '^LOAD 0 1 [1-9][0-9]* [1-9][0-9]* [1-9][0-9]*' "$work/console.log"
grep -Eq '^CPU_TIME 0 [1-9][0-9]* [1-9][0-9]*' "$work/console.log"
grep -qx CONFIG_CPU_FREQ_DEFAULT_GOV_SCHEDUTIL=y "$1/.config"
grep -q '^Monterey IPD conversion passed' "$work/console.log"
grep -q '^Monterey USB loopback passed' "$work/console.log"
if grep -qx CONFIG_CHARGER_MONTEREY=m "$1/.config"; then
	grep -q '^Monterey charger modules loaded' "$work/console.log"
fi
if grep -qx CONFIG_OCULUS_SYNCBOSS=m "$1/.config"; then
	grep -q '^Monterey SyncBoss module loaded' "$work/console.log"
fi
if grep -qx CONFIG_VIDEO_MONTEREY_CAMERAS=m "$1/.config"; then
	grep -q '^Monterey camera module loaded' "$work/console.log"
fi
if grep -qx CONFIG_DRM_MSM=m "$1/.config"; then
	grep -q '^Monterey display modules loaded' "$work/console.log"
fi
if grep -qx CONFIG_ATH10K_SNOC=m "$1/.config"; then
	grep -q '^Monterey radio modules loaded' "$work/console.log"
fi
if grep -qx CONFIG_MSM_GPUCC_8998=y "$1/.config" && [[ -n ${GPU_SYSROOT:-} ]]; then
	grep -q '^Simulation renderer: softpipe' "$work/console.log"
	grep -q '^Shader readback passed' "$work/console.log"
	grep -q '^Stress shader passed' "$work/console.log"
fi
if [[ -n ${GPU_VULKAN:-} ]]; then
	grep -q '^Monterey Vulkan readback passed' "$work/console.log"
fi
