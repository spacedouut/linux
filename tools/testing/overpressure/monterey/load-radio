#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Load drivers on demand. The modem stays offline until explicitly started.
set -eu

load()
{
	for name do
		[ -d "/sys/module/$name" ] || insmod "/radio/$name.ko"
	done
}

case "${1-}" in
	bt)
		load pwrseq_core btqca hci_uart
		;;
	wifi)
		if [ ! -d /sys/module/arm_smmu ]; then
			# Only take over the Wi-Fi memory controller (16c0000).
			# In particular the bootloader can still be using the display.
			devices=/sys/bus/platform/devices
			for id in 1680000 5040000 5100000 cd00000; do
				if [ -d "$devices/$id.iommu" ]; then
					echo deferred > "$devices/$id.iommu/driver_override"
				fi
			done
			insmod /arm_smmu.ko
		fi
		load pwrseq_core rmtfs_mem qcom_pdr_msg qcom_pd_mapper qcom_pil_info mdt_loader \
			qcom_common qcom_q6v5 qcom_q6v5_mss ath10k_snoc
		;;
	*)
		echo 'Usage: load-radio bt|wifi' >&2
		exit 2
		;;
esac
