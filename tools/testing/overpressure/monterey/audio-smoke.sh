#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Manually run on an authorized, off-head bench with firmware already loaded.
# Refuse any card other than the new driver. No capture files are produced.
set -eu
duplex=1
if [ "${1-}" = --playback-only ]; then
	duplex=0
	shift
fi
[ "$#" -eq 1 ] || { echo "Usage: $0 [--playback-only] CARD_NUMBER" >&2; exit 2; }
card=${1:?Supply the numeric Quest 1 card index}
case "$card" in *[!0-9]*) exit 2 ;; esac
[ "$(cat /sys/module/monterey/parameters/bench_output)" = N ] || {
	echo "Require a boot with both amplifier routes locked out" >&2
	exit 1
}
amixer -D "hw:$card" info | grep -F 'Quest 1' >/dev/null
set_control() {
	amixer -q -D "hw:$card" cset "name=$1" "$2"
}
play='PRI_MI2S_RX Audio Mixer MultiMedia1'
capture='MultiMedia2 Mixer PRI_MI2S_TX'
pid=
cleanup() {
	if [ -n "$pid" ]; then
		kill "$pid" 2>/dev/null || :
		wait "$pid" 2>/dev/null || :
	fi
	set_control 'Playback Route' Off || :
	set_control 'Mic Capture Switch' off || :
	set_control "$play" off || :
	if [ "$duplex" -eq 1 ]; then
		set_control "$capture" off || :
	fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
set_control 'Playback Route' Off
set_control 'Mic Capture Switch' off
set_control "$play" on
set -- -t raw -r 48000 -f S16_LE -c 2 --period-size=960 --buffer-size=3840
if [ "$duplex" -eq 0 ]; then
	timeout 7 aplay -D "hw:$card,0" "$@" -d 2 /dev/zero
	echo "Silent playback completed."
	exit 0
fi
set_control "$capture" on
timeout 14 arecord -D "hw:$card,1" "$@" -d 8 - >/dev/null &
pid=$!
sleep 1
timeout 9 aplay -D "hw:$card,0" "$@" -d 4 /dev/zero
status=0
wait "$pid" || status=$?
pid=
[ "$status" -eq 0 ] || exit "$status"
echo "Silent duplex completed. Verify both amp enables stayed low on the scope."
