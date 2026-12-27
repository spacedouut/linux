#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# One read-only snapshot, TSV. Run with BusyBox sh, with proc and sysfs mounted.
set -u
sys=${SYSFS:-/sys}
proc=${PROCFS:-/proc}
read -r stamp rest < "$proc/uptime" || exit 1
emit()
{
	printf '%s\t%s\t%s\n' "$stamp" "$1" "$2"
}

field()
{
	if IFS= read -r val 2>/dev/null < "$2"; then
		emit "$1" "$val"
	else
		emit "$1" ERR
	fi
}

cpu="$sys/devices/system/cpu"
field online "$cpu/online"
field ceiling_khz "$sys/module/thermal_sys/parameters/monterey_max_khz"
for node in "$sys"/class/hwmon/hwmon*; do
	[ -r "$node/name" ] || continue
	read -r name < "$node/name" || continue
	[ "$name" = pwmfan ] || continue
	emit pwmfan "${node##*/}"
	for f in pwm1 pwm1_enable fan1_input; do field "$f" "$node/$f"; done
done
for node in "$sys"/class/thermal/thermal_zone*; do
	[ -r "$node/type" ] || continue
	read -r name < "$node/type" || continue
	case "$name" in
	cpu[0-7]-thermal|gpu-top-thermal|gpu-bottom-thermal|mem-thermal|battery-thermal)
		for f in temp mode policy; do field "$name.$f" "$node/$f"; done
		for link in "$node"/cdev*; do
			[ -L "$link" ] || continue
			field "$name.${link##*/}" "$link/type"
		done
		;;
	esac
done
for node in "$sys"/class/thermal/cooling_device*; do
	[ -r "$node/type" ] || continue
	read -r name < "$node/type" || continue
	case "$name" in
	cpufreq-*|pwm-fan)
		for f in cur_state max_state; do field "$name.$f" "$node/$f"; done
		;;
	esac
done
for node in "$cpu"/cpufreq/policy*; do
	[ -d "$node" ] || continue
	for f in related_cpus scaling_driver scaling_governor scaling_min_freq \
		 scaling_max_freq scaling_cur_freq scaling_available_frequencies; do
		field "${node##*/}.$f" "$node/$f"
	done
done
while IFS= read -r line; do
	case "$line" in *pwm-fan*) emit fan_irq "$line" ;; esac
done < "$proc/interrupts"
emit end ok
