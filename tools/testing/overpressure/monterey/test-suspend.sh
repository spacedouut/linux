#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Only suspend to idle. Arm a backup wakeup for the power button test.
set -eu

fail()
{
	echo "test-suspend: $*" >&2
	exit 1
}

mode=${1-}
seconds=${2-15}
case "$mode" in
timer|key) ;;
*) fail "usage: test-suspend timer|key [10-120 seconds]" ;;
esac
case "$seconds" in
''|0*|*[!0-9]*) fail "invalid wake delay" ;;
esac
if [ "$#" -gt 2 ] || [ "${#seconds}" -gt 3 ] || [ "$seconds" -lt 10 ] || [ "$seconds" -gt 120 ]; then
	fail "expected 10 to 120 seconds"
fi

power=/sys/power
rtc=/sys/class/rtc/rtc0
alarm=$rtc/wakealarm
stats=$power/suspend_stats
grep -qw freeze "$power/state" || fail "suspend to idle unavailable"
if [ ! -r "$alarm" ] || [ ! -w "$alarm" ] ||
	[ "$(cat "$rtc/device/power/wakeup")" != enabled ]; then
	fail "RTC wake unavailable"
fi
pending=$(cat "$alarm")
[ -z "$pending" ] || fail "RTC alarm already armed"
if [ "$mode" = key ]; then
	key=
	for dev in /sys/bus/platform/devices/*; do
		[ -f "$dev/uevent" ] || continue
		grep -qx DRIVER=pm8941-pwrkey "$dev/uevent" || continue
		grep -q 'pwrkey' "$dev"/input/input*/name 2>/dev/null || continue
		key=$dev
		break
	done
	if [ -z "$key" ] || [ "$(cat "$key/power/wakeup")" != enabled ]; then
		fail "power button wake unavailable"
	fi
fi

# pm_wakeup_irq is available only with PM_SLEEP_DEBUG. Check the two
# PMIC interrupt counters on the normal build as well.
interrupts()
{
	awk -v name="$1" '
		$NF == name {
			for (i = 2; i <= NF && $i ~ /^[0-9]+$/; i++)
				total += $i
			found++
		}
		END { if (found != 1) exit 1; print total + 0 }
	' /proc/interrupts
}

before=$(cat "$stats/success")
alarms=$(interrupts pm8xxx_rtc_alarm) || fail "RTC interrupt missing"
keys=$(interrupts pm8941_pwrkey) || fail "power button interrupt missing"
start=$(cat "$rtc/since_epoch")
echo "+$seconds" >"$alarm"
trap 'echo 0 >"$alarm"' EXIT
deadline=$(cat "$alarm")
[ "$deadline" -ge "$((start + seconds))" ] || fail "alarm readback failed"
echo "Suspending to idle, alarm in $seconds seconds"
echo freeze >"$power/state"
elapsed=$(( $(cat "$rtc/since_epoch") - start ))
after_alarm=$(interrupts pm8xxx_rtc_alarm)
after_key=$(interrupts pm8941_pwrkey)
alarm_delta=$((after_alarm - alarms))
key_delta=$((after_key - keys))
echo "Resumed after $elapsed seconds. RTC interrupts $alarm_delta, button interrupts $key_delta"
[ "$(cat "$stats/success")" -eq "$((before + 1))" ] || fail "suspend did not complete"
case "$mode" in
timer)
	if [ "$alarm_delta" -ne 1 ] || [ "$key_delta" -ne 0 ] || [ "$elapsed" -lt "$seconds" ]; then
		fail "expected the RTC alarm alone"
	fi
	;;
key)
	if [ "$key_delta" -le 0 ] || [ "$alarm_delta" -ne 0 ] || [ "$elapsed" -ge "$seconds" ]; then
		fail "expected Power before the RTC alarm"
	fi
	;;
esac
echo "$mode wake passed"
