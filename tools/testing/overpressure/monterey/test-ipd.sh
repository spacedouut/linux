#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Synthetic voltages and travel limits for the RAM-test reader.
set -eu
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
export IIO_ROOT="$root" IPD_CAL="$root/cal"
mkdir "$root/iio:device7"
input=$root/iio:device7/in_voltage_ipd_sensor_input
echo 1100000 >"$input"
[ "$(check-ipd 2)" = "$(printf '1100000 uV\n1100000 uV')" ]
mkdir "$IPD_CAL"
echo 300 >"$IPD_CAL/IPD_MIN"
printf '+1650\r\n' >"$IPD_CAL/IPD_MAX"
echo 4.4 >"$IPD_CAL/IAD_MIN"
echo 17.4 >"$IPD_CAL/IAD_MAX"
[ "$(check-ipd)" = '1100000 uV  64.78 mm' ]
echo 250000 >"$input"
[ "$(check-ipd)" = '250000 uV  59.00 mm' ]
echo 1700000 >"$input"
[ "$(check-ipd)" = '1700000 uV  72.00 mm' ]
echo 300 >"$IPD_CAL/IPD_MAX"
if check-ipd 2>/dev/null; then exit 1; fi
rm "$IPD_CAL/IAD_MIN"
if check-ipd 2>/dev/null; then exit 1; fi
rm -r "$IPD_CAL"
echo invalid >"$input"
if check-ipd 2>/dev/null; then exit 1; fi
mkdir "$root/iio:device8"
echo 250000 >"$input"
echo 250000 >"$root/iio:device8/in_voltage_ipd_sensor_input"
if check-ipd 2>/dev/null; then exit 1; fi
echo "Monterey IPD conversion passed"
