#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Report the slider voltage and, when calibrated, the lens spacing.
set -eu

count=${1:-1}
case "$count" in
''|*[!0-9]*) echo "Usage: check-ipd [samples, 1-600]" >&2; exit 2 ;;
esac
[ "$#" -le 1 ] && [ "$count" -ge 1 ] && [ "$count" -le 600 ] || exit 2
set -- "${IIO_ROOT:-/sys/bus/iio/devices}"/iio:device*/in_voltage_ipd_sensor_input
if [ "$#" -ne 1 ] || [ ! -r "$1" ]; then
	echo "Expected one PM8998 lens slider" >&2
	exit 1
fi
sensor=$1
cal=${IPD_CAL:-/etc/ipd}
set --
if [ -d "$cal" ]; then
	for key in IPD_MIN IPD_MAX IAD_MIN IAD_MAX; do
		value=$(cat "$cal/$key")
		value=${value%"$(printf '\r')"}
		set -- "$@" "$value"
	done
else
	echo "No factory calibration. Reporting voltage only." >&2
fi

while [ "$count" -gt 0 ]; do
	uv=$(cat "$sensor")
	awk -v uv="$uv" -v calibrated="$#" -v lo="${1-}" -v hi="${2-}" \
	    -v near="${3-}" -v far="${4-}" '
	# Interpolate resistance, not voltage. The fixed resistor cancels.
	function ratio(mv) { return mv / (3300 - mv) }
	function number(x) { return x ~ /^[+]?([0-9]+([.][0-9]*)?|[.][0-9]+)$/ }
	BEGIN {
		if (uv !~ /^[0-9]+$/ || uv <= 0 || uv > 1875000) {
			print "Invalid IPD sensor voltage" > "/proc/self/fd/2"
			exit 1
		}
		if (!calibrated) {
			printf "%d uV\n", uv
			exit
		}
		if (!number(lo) || !number(hi) || !number(near) || !number(far) ||
		    lo + 0 <= 0 || lo + 0 >= hi + 0 || hi + 0 > 1875 ||
		    near + 0 >= far + 0 || far + 0 > 25) {
			print "Invalid IPD calibration" > "/proc/self/fd/2"
			exit 1
		}
		mv = uv / 1000
		if (mv < lo) mv = lo
		if (mv > hi) mv = hi
		k = (ratio(mv) - ratio(lo)) / (ratio(hi) - ratio(lo))
		printf "%d uV  %.2f mm\n", uv, 54.6 + near + k * (far - near)
	}'
	count=$((count - 1))
	[ "$count" -eq 0 ] || sleep 0.1
done
