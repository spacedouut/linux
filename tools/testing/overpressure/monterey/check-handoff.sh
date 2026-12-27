#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Exercise Monterey's actual ramdisk scripts with synthetic storage and configfs.
set -eu
[ "$#" = 1 ] || { echo "usage: $0 MONTEREY/ramdisk" >&2; exit 2; }
ramdisk=$(realpath "$1")
# No host devices, process tree or real mounts. Requires static host BusyBox.
exec bwrap --unshare-all --die-with-parent --clearenv --setenv PATH /bin \
	--ro-bind "$(command -v busybox)" /bin/busybox \
	--ro-bind "$ramdisk/storage" /storage \
	--ro-bind "$ramdisk/prepare" /prepare --ro-bind "$ramdisk/gadget" /gadget \
	/bin/busybox sh -eu <<'EOF'
/bin/busybox --install -s /bin
mkdir -p /sys/kernel/config/usb_gadget /proc /dev /run/monterey/firmware/qca
sh /gadget
g=/sys/kernel/config/usb_gadget/g1
for f in ncm.usb0 acm.GS0; do
	test -d "$g/functions/$f"
	test "$(readlink -f "$g/configs/c.1/$f")" = "$g/functions/$f"
done
test "$(cat "$g/idVendor")" = 0x1d6b
test "$(cat "$g/idProduct")" = 0x0104
echo "Gadget layout passed"

# Use regular files as block nodes. No device from the host is visible.
mkdir -p /sys/firmware/devicetree/base /sys/class/block
board=/sys/firmware/devicetree/base/qcom,board-id
printf '\000\000\000\010\000\000\000\014' >"$board"
touch /proc/mounts
for i in $(seq 1 63); do
	mkdir "/sys/class/block/sda$i"
	touch "/sys/class/block/sda$i/uevent" "/dev/sda$i"
done
label=/sys/class/block/sda3/uevent
echo PARTNAME=userdata_backup >/sys/class/block/sda2/uevent
echo PARTNAME=userdata >"$label"
storage() (
	set -eu
	test() {
		if [ "$1" = -b ]; then [ -f "$2" ]; else command test "$@"; fi
	}
	blockdev() {
		case $1 in
		--setro) echo 1 >"$2" ;;
		--getro) cat "$2" ;;
		--getsz) echo "$sectors" ;;
		*) return 1 ;;
		esac
	}
	sleep() { :; }
	. /storage
)
refuse() {
	set +e
	storage
	result=$?
	set -e
	test "$result" != 0
}
sectors=109571992
found=$(storage)
test "$found" = /dev/sda3
for device in /dev/sda*; do test "$(cat "$device")" = 1; done
sectors=1
refuse
sectors=109571992
echo PARTNAME=userdata >/sys/class/block/sda4/uevent
refuse
: >/sys/class/block/sda4/uevent
: >"$label"
refuse
echo PARTNAME=userdata >"$label"
printf '\000\000\000\010\000\000\000\016' >"$board"
refuse
printf '\000\000\000\010\000\000\000\014' >"$board"
rm /sys/class/block/sda63/uevent
refuse
echo "Quest A discovery, read-only locks and ambiguous layout rejection passed"

blockdev() {
	test "$*" = "--getro /dev/test" || return 1
	echo "$ro"
}
mount() {
	case "$*" in
	"-t ext4 -o ro,noload,nodev,nosuid /dev/test /lower")
		echo '/dev/test /lower ext4 ro,noload,nodev,nosuid 0 0' >/proc/mounts ;;
	"-t tmpfs -o mode=0755,size=50% tmpfs /cow") ;;
	"-t overlay -o lowerdir=/lower,upperdir=/cow/up,workdir=/cow/work overlay /newroot")
		cp -a /lower/. /newroot/ ;;
	*) echo "unexpected mount $*" >&2; return 1 ;;
	esac
}
umount() { test "$1" = /lower || test "$1" = /cow; }
chroot() {
	test "$*" = "/newroot /usr/lib/systemd/systemd --version" || return 1
	test -x /newroot/usr/lib/systemd/systemd
	touch /checked
}
mkdir -p /lower/usr/lib/systemd /lower/etc/systemd/system /lower/dev /lower/proc \
	/lower/sys /lower/run /lower/quest1 /newroot /cow
echo original >/lower/etc/fstab
systemd=/lower/usr/lib/systemd/systemd
touch "$systemd"
# Invoke outside an 'if' so the sourced script's set -e is effective.
prepare() (
	set -eu
	set -- /dev/test
	. /prepare
)
reject() {
	set +e
	prepare
	result=$?
	set -e
	test "$result" != 0
	test ! -e /run/quest1-root
	test ! -e /checked
	test ! -e /cow/up
}
ro=1
reject
chmod +x "$systemd"
ro=0
reject
ro=1
for d in boot roots; do
	mkdir "/lower/quest1/$d"
	reject
	rmdir "/lower/quest1/$d"
done
prepare
test -e /checked
test "$(cat /run/quest1-root)" = legacy
test "$(cat /lower/etc/fstab)" = original
test -f /newroot/etc/fstab && test ! -s /newroot/etc/fstab
for unit in quest1-update.service quest1-update-confirm.service serial-getty@ttyGS0.service; do
	test "$(readlink "/newroot/etc/systemd/system/$unit")" = /dev/null
done
test -d /run/fw/qca
test "$(readlink /newroot/etc/systemd/system/android-tracking-boot.service)" = /dev/null
grep -qx OriginalName=usb0 /run/systemd/network/00-monterey.link
grep -qx Name=usb0 /run/systemd/network/00-monterey.network
grep -qx Unmanaged=yes /run/systemd/network/00-monterey.network
grep -qx match-device=interface-name:usb0 /run/NetworkManager/conf.d/90-monterey.conf
grep -qx managed=0 /run/NetworkManager/conf.d/90-monterey.conf
echo "Legacy selection, overlay masks and USB handoff policy passed"
EOF
