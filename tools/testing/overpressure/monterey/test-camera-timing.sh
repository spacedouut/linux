#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Buffer the hub pulses while quad-stream collects frame headers.
set -eu

for dev in /sys/bus/iio/devices/iio:device*; do
	[ "$(cat "$dev/name")" = syncboss-frame-sync ] || continue
	cd "$dev"
	[ "$(cat buffer/enable)" = 0 ] || { echo 'Timing already in use' >&2; exit 1; }
	[ "$(cat current_timestamp_clock)" = monotonic ] || {
		echo 'Select the monotonic clock for frame sync first' >&2
		exit 1
	}
	for channel in count0 count1 timestamp; do
		echo 1 >"scan_elements/in_${channel}_en"
	done
	# 60 seconds at 30 Hz, plus time to configure the receivers.
	echo 2048 >buffer/length
	echo 1 >buffer/enable
	trap 'echo 0 >buffer/enable' EXIT
	quad-stream "${1-5}" "/dev/${dev##*/}"
	exit
done
echo 'Load the SyncBoss driver first' >&2
exit 1
