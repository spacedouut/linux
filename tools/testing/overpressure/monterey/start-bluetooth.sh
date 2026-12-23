#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# This console image has one user. The bus and all bonds live in RAM.
set -eu
umask 077
load-radio bt
[ -c /dev/uhid ] || { echo "Missing /dev/uhid" >&2; exit 1; }

mkdir -p /run/dbus /var/lib/bluetooth /etc/bluetooth
if [ ! -S /run/dbus/system_bus_socket ]; then
	echo 'root:x:0:0:root:/:/bin/sh' > /etc/passwd
	echo 'root:x:0:' > /etc/group
	dbus-uuidgen --ensure=/etc/machine-id
	dbus-daemon --config-file=/etc/monterey-bus.conf --fork
fi
if ! pidof bluetoothd >/dev/null; then
	bluetoothd -n >/run/bluetooth.log 2>&1 &
fi

for _ in $(seq 1 10); do
	if dbus-send --system --print-reply --dest=org.bluez / \
		org.freedesktop.DBus.ObjectManager.GetManagedObjects >/dev/null 2>&1; then
		echo "BlueZ is ready"
		exit 0
	fi
	sleep 1
done
cat /run/bluetooth.log >&2
exit 1
