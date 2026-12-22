# Quest 1 live hardware reference

These files capture the live hardware description and kernel configuration from
one Meta Quest 1 running SteamOS on the vendor kernel `4.4.205-perf+`.

* `live-fdt.dts` is a source-form rendering of `/sys/firmware/fdt`.
* `vendor-4.4.config` is `/proc/config.gz` expanded to plain text.

The FDT rendering omits boot arguments, KASLR and RNG seeds, initramfs
addresses, serial numbers, and MAC addresses. It preserves the board and SoC
identifiers and the other hardware properties from that boot.

These are bring-up references from the 4.4 system. The config is not a 7.2
defconfig, and the decompiled tree has not been adapted to Linux 7.2 device-tree
bindings. Use them to compare hardware details while writing the upstream-style
device tree and 7.2 configuration.

## First 7.2 test

The test runs from memory and starts a command prompt over a USB cable.
The display stays off and the board description leaves internal storage disabled.
Use a trusted test computer. Anyone connected to this USB console has a root
shell without a password. The test system does not start a network service.

The [board file](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dts)
describes the **PVT B Samsung** variant. The working headset reported
`qcom,msm-id = <319 0x20001>` and `qcom,board-id = <8 0xc>`. In the working
boot image, this is the seventh of 14 hardware descriptions. Check both IDs
on a different headset before choosing its board file. A matching product
name alone does not identify the screen or board revision.

The firmware leaves gaps in the RAM available to Linux. The board file reserves
those ranges, including the 36 MiB splash screen at the address observed after
boot. The 4.4 tree contains several misleading addresses in node names. Use
the values in `reg` when comparing the ranges. The 7.2 file also keeps the
SoC's existing reservations for remote storage services and wireless firmware.
The modem, other remote processors and display remain disabled.

### Rebuild and check on a computer

Run these commands from the kernel repository. Set `busybox` to a static
arm64 BusyBox executable with the ash shell, installer, setsid, stty and
module tools. The test uses a cross compiler, dtc, Python with libfdt,
dtschema, gzip and QEMU's arm64 system emulator. Use a separate output
directory for this small configuration. It starts from Linux defaults and
selects the drivers needed for this test. The full Steam Frame configuration
is for later userspace testing.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/kernel"
testdir=tools/testing/overpressure/monterey
dtb="$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtb"

make KCONFIG_ALLCONFIG="$PWD/arch/arm64/configs/monterey.config" alldefconfig
make -j4 Image.gz modules
make CHECK_DTBS=y qcom/msm8998-oculus-monterey.dtb
"$testdir/check-board.py" "$dtb"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
```

The board check compares the compiled description with the 4.4 snapshot.
It checks memory coverage and overlaps, board IDs, storage and USB mode.

The emulator boots the same kernel on a virtual ARM computer with its own
hardware description. It adds a simulated USB cable and a test client to
a separate copy of the temporary filesystem. The client asks the shell
for the running Linux version and checks the reply before shutting down.
A pass proves the shell and USB serial software work together in the emulator.
Only a headset can test the real power supplies, memory layout, USB port and
bootloader.

These commands produce separate build components. Before preparing a boot
image, check the target unit's board, boot format and way back to its
previous system. Keep the working 4.4 headset unchanged.
