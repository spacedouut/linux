#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise the initramfs interfaces on QEMU virt. No physical USB or disk.
set -euo pipefail
runtime=false
if [[ ${1-} == --runtime ]]; then
	shift
	runtime=true
fi
ufs=()
if [[ ${1-} == --ufs ]]; then
	shift
	: "${3:?--ufs requires the path to rootsel.sh}"
	ufs=(-device 'ufs,id=ufs0,serial=monterey')
fi
build=${1:?usage: qemu.sh [--runtime] [--ufs] BUILD_DIR STATIC_ARM64_BUSYBOX [ROOTSEL_SH]}
busybox=${2:?provide a static arm64 BusyBox}
if (( $# > 3 )); then
	echo "unexpected arguments" >&2
	exit 2
fi
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

cat > "$tmp/init" <<'INIT'
#!/bin/busybox sh
set -eu
bb=/bin/busybox
$bb mount -t proc none /proc
$bb mount -t sysfs none /sys
$bb mount -t devtmpfs none /dev
$bb mount -t configfs none /sys/kernel/config
$bb mkdir /sys/kernel/config/usb_gadget/g1
cd /sys/kernel/config/usb_gadget/g1
echo 0x1d6b > idVendor
echo 0x0104 > idProduct
$bb mkdir functions/ncm.usb0 functions/acm.GS0 configs/c.1
$bb ln -s functions/ncm.usb0 configs/c.1/
$bb ln -s functions/acm.GS0 configs/c.1/
echo "Monterey: $($bb uname -r) initramfs and NCM+ACM configuration OK"
if [ -x /bin/lse-test ]; then
	count=/sys/module/lse_emul/parameters/count
	before=$($bb cat "$count")
	/bin/lse-test
	after=$($bb cat "$count")
	test "$((after - before))" -ge 48192

	# Run device callbacks, then enter s2idle with a PL031 wake alarm.
	echo devices > /sys/power/pm_test
	echo freeze > /sys/power/state
	echo none > /sys/power/pm_test
	rtc=/sys/class/rtc/rtc0
	echo +3 > "$rtc/wakealarm"
	deadline=$($bb cat "$rtc/wakealarm")
	echo freeze > /sys/power/state
	test "$($bb cat "$rtc/since_epoch")" -ge "$deadline"
	echo "Monterey: LSE traps, device suspend and RTC wake OK"
fi
if [ -f /storage.sh ]; then
	cd /
	$bb sh /storage.sh
fi
$bb poweroff -f
INIT
cat > "$tmp/contents" <<LIST
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
dir /bin 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /bin/busybox $busybox 0755 0 0
file /init $tmp/init 0755 0 0
LIST
if $runtime; then
	"${CROSS_COMPILE:-aarch64-linux-gnu-}gcc" -static -O2 -pthread -mno-outline-atomics \
		-o "$tmp/lse-test" "$(dirname "$0")/lse-test.c"
	echo "file /bin/lse-test $tmp/lse-test 0755 0 0" >> "$tmp/contents"
fi
if [[ $# == 3 ]]; then
	root="$tmp/data/quest1/roots/test"
	mkdir -p "$tmp/data/quest1/boot" "$root/usr/lib/quest1/pacman" "$root/usr/lib/systemd"
	echo test > "$tmp/data/quest1/boot/default"
	touch "$root/.complete" "$root/usr/lib/systemd/systemd"
	chmod +x "$root/usr/lib/systemd/systemd"
	mkfs.vfat -C "$root/modem.img" 4096 >/dev/null
	truncate -s 32M "$tmp/data.img"
	mkfs.ext4 -Fq -d "$tmp/data" "$tmp/data.img"
	cat >> "$tmp/contents" <<LIST
file /storage.sh $(dirname "$0")/qemu-storage.sh 0644 0 0
file /rootsel.sh $3 0644 0 0
LIST
	if (( ${#ufs[@]} )); then
		# QEMU UFS uses 4096-byte sectors. Start userdata at 1 MiB.
		truncate -s 64M "$tmp/ufs.raw"
		printf 'label: gpt\nstart=256, size=8192, name="userdata"\n' |
			sfdisk --sector-size 4096 --quiet "$tmp/ufs.raw"
		dd if="$tmp/data.img" of="$tmp/ufs.raw" bs=1M seek=1 conv=notrunc status=none
		ufs+=(-drive "if=none,file=$tmp/ufs.raw,format=raw,id=lu0"
		      -device 'ufs-lu,drive=lu0,bus=ufs0,lun=0')
	else
		echo "file /data.img $tmp/data.img 0600 0 0" >> "$tmp/contents"
	fi
fi
"$build/usr/gen_init_cpio" -t 0 "$tmp/contents" | gzip -n > "$tmp/initramfs.gz"
timeout 60 qemu-system-aarch64 -machine virt,gic-version=3 -cpu cortex-a72 \
	-m 512 -smp 2 -nodefaults -display none -serial stdio -no-reboot "${ufs[@]}" \
	-kernel "$build/arch/arm64/boot/Image" -initrd "$tmp/initramfs.gz" \
	-append 'console=ttyAMA0 panic=-1' | tee "$tmp/log"
release=$(cat "$build/include/config/kernel.release")
grep -Fq "Monterey: $release initramfs and NCM+ACM configuration OK" "$tmp/log"
if [[ $# == 3 ]]; then
	grep -Fq "Monterey: $release root selection, shared mounts, VFAT and overlay OK" "$tmp/log"
fi
if (( ${#ufs[@]} )); then
	grep -Fq "Monterey: found userdata on /dev/sda1" "$tmp/log"
fi
if $runtime; then
	grep -Fq "Monterey: LSE traps, device suspend and RTC wake OK" "$tmp/log"
fi
grep -Fq "reboot: Power down" "$tmp/log"
