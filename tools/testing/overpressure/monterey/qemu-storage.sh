# SPDX-License-Identifier: GPL-2.0-only
# shellcheck shell=sh
# Executed in QEMU with a throwaway versioned install.
set -eu
export PATH=/bin
/bin/busybox --install -s /bin
mkdir /data /newroot /firmware /run
mount -t tmpfs none /run
# Exercise udhcpd's interface bind even without a physical USB host.
ifconfig lo 127.0.0.1 up
cat >/run/udhcpd.conf <<EOF
interface lo
start 127.0.0.2
end 127.0.0.2
max_leases 1
pidfile /run/udhcpd.pid
lease_file /run/udhcpd.leases
EOF
touch /run/udhcpd.leases
udhcpd -f /run/udhcpd.conf &
server=$!
sleep 1
kill -0 "$server"
kill "$server"
wait "$server" || :
if test -f /data.img; then
	losetup /dev/loop0 /data.img
	ud=/dev/loop0
else
	# Match the partition discovery interface used by Quest1-SteamOS.
	node=$(grep -lx PARTNAME=userdata /sys/class/block/sd*/uevent)
	test "$node" = /sys/class/block/sda1/uevent
	ud=/dev/sda1
	test -b "$ud"
	echo "Monterey: found userdata on $ud"
fi
mount -t ext4 -o rw,noatime,lazytime "$ud" /data
# shellcheck source=/dev/null
. /rootsel.sh
q1_select /data "$(cat /proc/cmdline)"
[ "$Q1_ID" = test ] && [ "$Q1_WHY" = default ] || exit 1
q1_mount /data "$Q1_ID" /newroot
test -x /newroot/usr/lib/systemd/systemd
echo shared > /newroot/home/probe
test "$(cat /newroot/sysroot/home/probe)" = shared
losetup -r /dev/loop1 /newroot/modem.img
mount -t vfat -o ro,shortname=lower,uid=1000,gid=1000,dmask=222,fmask=333 /dev/loop1 /firmware
mkdir -p /newroot/system/vendor/lib64/hw
mkdir /run/up /run/work /run/hw
mount -t overlay none -o lowerdir=/newroot/system/vendor/lib64/hw,\
upperdir=/run/up,workdir=/run/work /run/hw
touch /run/hw/probe
test -f /run/up/probe
printf '%s' /run/fw > /sys/module/firmware_class/parameters/path
echo 2 > /sys/class/firmware/timeout
grep -Fq '[zstd]' /sys/block/zram0/comp_algorithm
mkdir /run/q1cpuset /run/q1cpu
mount -t cgroup -o cpuset none /run/q1cpuset
mount -t cgroup -o cpu none /run/q1cpu
test -f /run/q1cpu/cpu.shares
test -f /run/q1cpuset/tasks
test -r /proc/self/cpuset
sync
echo "Monterey: $(uname -r) root selection, shared mounts, VFAT and overlay OK"
