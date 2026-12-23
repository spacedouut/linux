#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Bring up the WLAN firmware without mounting storage or joining a network.
set -eu
fail()
{
	echo "$*" >&2
	exit 1
}

if [ "$(tr -d '\000' </proc/device-tree/model)" != "Oculus Quest (PVT, Samsung)" ] ||
	[ ! -f /lib/firmware/qcom/monterey/modem.mdt ] ||
	[ ! -f /lib/firmware/ath10k/WCN3990/hw1.0/board.bin ]; then
	fail "Need the Samsung PVT RAM image with Quest radio firmware"
fi
[ ! -e /dev/sda ] || fail "Unexpected internal storage"
load-radio wifi
r=/sys/class/remoteproc/remoteproc0
if [ "$(cat "$r/name")" != 4080000.remoteproc ] || [ "$(cat "$r/state")" != offline ]; then
	fail "Expected the modem to be offline"
fi
[ -c /dev/qcom_rmtfs_mem1 ] || fail "No shared memory for the modem"

# The processor expects these sizes even on the Wi-Fi-only APQ8998.
# rmtfs -r keeps any changes in its own memory. Never use partition mode.
mkdir /tmp/efs /tmp/tqftpserv
for file in modem_fs1 modem_fs2 modem_fsg modem_fsc; do
	count=512
	[ "$file" != modem_fsc ] || count=1
	dd if=/dev/zero of="/tmp/efs/$file" bs=4096 count="$count" 2>/dev/null
done
# Start the QRTR diagnostics service before the modem watchdog starts.
diag-router >/tmp/diag.log 2>&1 &
tqftpserv >/tmp/tftp.log 2>&1 &
rmtfs -r -o /tmp/efs >/tmp/efs.log 2>&1 &
sleep 1
qrtr-lookup >/tmp/services
for id in 14 4096 4097; do
	grep -Eq "^[[:space:]]*${id}[[:space:]]" /tmp/services || fail "Missing modem service $id"
done

# A bad firmware set should stop after the first failure.
echo disabled > "$r/recovery"
echo start > "$r/state"
for _ in $(seq 1 20); do
	[ "$(cat "$r/state")" = running ] || fail "Modem stopped. Check dmesg."
	if [ -e /sys/class/net/wlan0/phy80211 ]; then
		echo "Wi-Fi interface ready. No network selected."
		exit 0
	fi
	sleep 1
done
fail "No Wi-Fi interface. Check qrtr-lookup, /tmp/efs.log, /tmp/tftp.log and dmesg."
