#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Manually run on an authorized, off-head bench with firmware already loaded.
# Refuse any card other than the new driver. No capture files are produced.
set -eu
duplex=1
steamos=0
case "${1-}" in
--playback-only) duplex=0; shift ;;
--steamos-mi2s) steamos=1; shift ;;
esac
[ "$#" -eq 1 ] || {
	echo "Usage: $0 [--playback-only|--steamos-mi2s] CARD_NUMBER" >&2
	exit 2
}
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
capture='MultiMedia1 Mixer PRI_MI2S_TX'
rx='PRIM_MI2S_RX Format'
tx='PRIM_MI2S_TX Format'
player=
recorder=
restore=0
check_control() {
	amixer -D "hw:$card" cget "name=$1" | grep -q " : values=$2$"
}
must_reject() {
	if set_control "$1" "$2" 2>/dev/null; then
		echo "Unexpectedly accepted $1 = $2" >&2
		exit 1
	fi
}
restore_format() {
	set_control "$rx" S16_LE && check_control "$rx" 0 && check_control "$tx" 0
}
cleanup() {
	for pid in "$player" "$recorder"; do
		[ -n "$pid" ] || continue
		kill "$pid" 2>/dev/null || :
		wait "$pid" 2>/dev/null || :
	done
	set_control 'Playback Route' Off || :
	set_control 'Mic Capture Switch' off || :
	set_control "$play" off || :
	if [ "$duplex" -eq 1 ]; then
		set_control "$capture" off || :
	fi
	if [ "$restore" -eq 1 ]; then
		restore_format || echo "Failed to restore S16_LE" >&2
	fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
set_control 'Playback Route' Off
set_control 'Mic Capture Switch' off
if [ "$steamos" -eq 1 ]; then
	# Start at the known default and check that both aliases follow it.
	check_control "$rx" 0
	check_control "$tx" 0
	for ctl in 'Speaker Switch' 'Headphone Switch' 'Mic Switch'; do
		set_control "$ctl" 0,0
		check_control "$ctl" off,off
	done
	must_reject 'Speaker Switch' 1,1
	must_reject 'Headphone Switch' 1,1
	check_control 'Playback Route' 0
	check_control 'Mic Capture Switch' off
	restore=1
	set_control "$rx" S24_3LE
	check_control "$tx" 1
	set_control "$tx" S24_3LE
	set_control 'PRIM_MI2S_RX Channels' Two
	set_control 'PRIM_MI2S_TX Channels' Two
fi
set_control "$play" on
playback() {
	timeout 10 aplay --fatal-errors -D "hw:$card,0" -t raw -r 48000 -f S16_LE \
		-c 2 --period-size=960 --buffer-size=3840 -d "$1" /dev/zero &
	player=$!
}
record() {
	timeout 10 arecord --fatal-errors -D "hw:$card,0" -t raw -r 48000 -f S16_LE \
		-c 1 --period-size=960 --buffer-size=3840 -d "$1" - >/dev/null &
	recorder=$!
}
position() {
	awk '/^state:/ { run = ($2 == "RUNNING") }
	     /^hw_ptr/ { ptr = $3 }
	     END { if (!run || !ptr) exit 1; print ptr }' \
		"/proc/asound/card$card/pcm0$1/sub0/status"
}
overlap() {
	sleep 1
	position p >/dev/null
	position c >/dev/null
	if [ "$steamos" -eq 1 ]; then
		must_reject "$tx" S16_LE
		check_control "$rx" 1
		check_control "$tx" 1
	fi
}
progress() {
	# A mismatched slot width can leave both PCMs running at double speed.
	read -r start _ </proc/uptime
	before=$(position "$1")
	sleep 0.5
	after=$(position "$1")
	read -r end _ </proc/uptime
	awk -v side="$1" -v frames="$((after - before))" -v dt="$end" -v start="$start" '
		BEGIN {
			dt -= start
			if (dt <= 0) exit 1
			rate = frames / dt
			printf "PCM 0%s after peer close: %.0f frames/s\n", side, rate
			# Allow for period granularity and scheduling at the boot CPU cap.
			if (rate < 38400 || rate > 57600) exit 1
		}'
}

if [ "$duplex" -eq 0 ]; then
	playback 2
	wait "$player"
	player=
	echo "Silent playback completed."
	exit 0
fi
set_control "$capture" on

# Start cold with capture. Draining playback must not starve its reads.
record 5
sleep 1
playback 2
overlap
wait "$player"
player=
progress c
wait "$recorder"
recorder=

playback 5
sleep 1
record 2
overlap
wait "$recorder"
recorder=
progress p
wait "$player"
player=
if [ "$restore" -eq 1 ]; then
	restore_format
	restore=0
fi
echo "Silent duplex completed. Verify both amp enables stayed low on the scope."
