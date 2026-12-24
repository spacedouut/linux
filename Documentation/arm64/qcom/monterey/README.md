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

The [radios, sound and controls plan](peripherals.md) maps the two Samsung
boards to Linux drivers, firmware requirements and first hardware tests.

## Linux 7.2 RAM test

The first USB and cold start logs are from `monterey-test1`. The current
configuration builds `monterey-test41` with [volume button support](peripherals.md#volume-buttons).
The separate [test42 audio image](peripherals.md#audio-ram-test) plays stereo sound
on the Samsung PVT speakers. Linux
controls [CPU speed](cpu-speed.md) and [fan speed](fan.md) from boot.
[Two RAM boots](pvt-sdc-kernel-cooling.txt) used no startup scripts for either.

Keep the headset usable with another Linux distribution. Put the wiring
and operating limits in the board description. Use Linux drivers to run
the hardware and handle faults. Keep test commands, pictures and choices
about what the user sees in the test image.

Run `check-speed`, `check-cooling` and [`check-battery`](#battery-monitor)
in the USB shell to see the readings. The [CPU stress test](cpu-speed.md#cpu-stress-test)
runs only when you start it.
The separate [QEMU display test](samsung-display.md#two-screens-in-qemu)
starts the Samsung panel driver and shows a different picture for each eye.
On the Samsung PVT headset, [show-eyes](samsung-display.md#first-picture-on-the-headset)
draws into the picture buffer the bootloader left running.
The [head rotation test](peripherals.md#head-rotation) uses that same
buffer to show distant dots while the wearer looks around.
The [lens slider test](peripherals.md#lens-spacing-ipd) reads voltage and uses optional factory calibration.
The [camera test](cameras.md) streams all four tracking cameras together.
The [SteamOS boot test](steamos.md) uses the Samsung PVT B storage reader.
See [thermal protection](thermal.md) for the fan, processor and power chips.
The [sleep test](sleep.md) checks timed and power-button wake.

The standard test runs from memory and starts a command prompt over a USB cable.
It leaves the native display driver and internal storage disabled.
The [experimental Samsung PVT image](samsung-display.md#linux-control-of-both-screens)
lets Linux start, stop and restart both screens from the USB prompt.
The separate [Adreno 540 test](gpu.md) checks hardware rendering, automatic
GPU speed changes from 180 to 710 MHz and cooling from both GPU sensors.
Use [stress-gpu](gpu.md#gpu-and-screen-stress-test) to record heat, clock speed,
fan speed and battery use with both screens on.
Keep the standard image available for recovery.
Use a trusted test computer. Anyone connected to this USB console has a root
shell without a password. The test system does not start a network service.

Two Samsung variants share the same [memory and USB setup](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi).
Both use processor ID `<319 0x20001>`. Choose the board using the revision, not the boot slot.

| Revision | Board ID | File | Evidence |
|---|---|---|---|
| Samsung PVT | `<8 0xe>` | [PVT](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc.dts) | [Warm starts](pvt-sdc-boot.txt) and [cold start testing](pvt-sdc-cold-boot.txt) on the second headset |
| Samsung PVT B | `<8 0xc>` | [PVT B](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dts) | [Linux 7.2 and the installed SteamOS service manager](steamos.md#samsung-pvt-b-result) |

The firmware leaves gaps in the RAM available to Linux. The board file reserves
those ranges, including the 36 MiB splash screen at the address observed after
boot. The 4.4 tree contains several misleading addresses in node names. Use
the values in `reg` when comparing the ranges. The 7.2 file also keeps the
SoC's existing reservations for remote storage services and wireless firmware.
The modem, other remote processors and display remain disabled.

### Battery monitor

Run `check-battery` in the USB shell to see the battery percentage, voltage,
temperature and current direction. Run `check-cooling` to see fan speed and
the hottest of the 21 sensors, including the battery.

The [driver](../../../../drivers/power/supply/qcom_pmi8998_fg.c) reads the
PMI8998 gauge that the firmware already started. Linux exposes the readings
under `/sys/class/power_supply/pmi8998-bms/`. The battery also has a thermal
zone called `battery-thermal` (called `pmi8998-bms` through test10).
Find it by its type because the zone number can change at boot.

| File | Meaning |
|---|---|
| `present` | 1 when a battery is detected |
| `capacity` | Gauge estimate in percent |
| `voltage_now` | Microvolts |
| `current_now` | Microamps, positive into the battery and negative out |
| `temp` | Tenths of a degree Celsius |

The driver reads the charge estimate only when the gauge is running and
ready. It retries if the two hardware copies disagree. If they still differ,
the percentage is unavailable. It leaves the battery profile and charger
settings untouched. Current direction describes the measured flow of power.
The driver does not report whether the charger has finished its cycle.

Across [two RAM boots](pvt-sdc-battery.txt), six sets of readings matched
the gauge registers. The headset was plugged in at 100% and reported
4.251–4.252 V and 28.6–28.9 °C. The battery thermal zone agreed with the
power supply readings. These tests check the conversion of the hardware
values. Battery calibration, unplugged operation, low charge and charging
limits still need separate tests.

### Charge control on the Samsung PVT test headset

The [charger board](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-charging.dts)
keeps charging experiments separate from the other RAM boots. The default
driver only watches the charger. Firmware can keep charging while Linux
runs, even on the original boards with no charger driver.

On a 30-second RAM boot the battery was at 97%, 4.250 V and 29.6 °C.
The identification resistor measured 98,632 ohms, matching a 100 kΩ pack.
Before the test the gauge measured 137.7 mA going into the battery. With
Linux holding charging paused, the chip reported `Not charging` and three
gauge readings were 6.3 mA. The USB input limit stayed at 500 mA.
After the return to fastboot, the next RAM boot measured 136.7 mA going
in before loading the driver. The charger then reported `Charging`.
Both boots left the boot slot and retry counts unchanged.

**Still unverified on hardware** are starting a charge under Linux control,
following the limits through a full charge, handling a cable change and
stopping on a watchdog timeout. The battery was already above the limit
for an unknown cycle count. This test never requested a charging current.

#### What was ported

* The [charge tables](../../../../drivers/power/supply/monterey_charge.h)
  come from Meta's 4.4 `drivers/power/supply/qcom/step-chg-jeita.c`.
  The 4.4 gauge selects battery data by resistance, but software chooses
  the charging profile separately. We reject the 75 kΩ demo pack and
  the overlap with its tolerance band. With no profile selector or cycle
  count available, Linux uses the stricter profile and the oldest battery
  tier. That caps voltage at 4.20 V, falling to 4.06 V above 35 °C.
  The charger rounds limits down to the nearest hardware step.
* The [driver](../../../../drivers/power/supply/monterey_charger.c) uses
  the SMB2 register layout and current steps from `qpnp-smb2.c`,
  `smb-reg.h` and `smb-lib.c`. It keeps the existing USB input limit,
  hardware temperature protection and any lower firmware charge limits.
  On B, the gauge thresholds were 1 and 43 °C. The 4.4 board file allows
  up to 50 °C. Linux respects the lower cutoff.
* With `manage=1` the driver takes control with charging paused. The
  `charge_control_limit` setting follows Meta's thermal levels. Level 4
  pauses, 3 caps current at 500 mA, 2 at 1.5 A, and 1 and 0 still obey
  the board's 1.9 A maximum. All levels obey the battery limits. The
  active path checks the gauge and charger every five seconds and on
  USB or fault interrupts. A tighter limit takes effect immediately.
  Unlike the original 64-second warning, the watchdog is set to warn
  after 16 seconds and inhibit charging eight seconds later if servicing
  stops. Suspend and shutdown request a pause.
* This port leaves the gauge's learned data and USB power negotiation
  alone. It does not reload the 4.4 battery profiles, request higher USB
  voltages or provide power to USB accessories.

#### Repeat the read-only check

Use the build tools below with a separate output directory. The emulator
tests both charging profiles, battery selection, temperature thresholds,
cycle counts and thermal limits without connecting a headset.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/charger"
testdir=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config > "$KBUILD_OUTPUT/fragment"
cat "$testdir/charging.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-sdc-charging.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
MONTEREY_TIMED_RETURN=1 "$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-charging "$KBUILD_OUTPUT/charger.img"
```

After the RAM boot, use the USB console to compare the gauge before and
after the monitor loads. The timer returns the headset to fastboot.

```sh
check-battery
insmod /qcom-spmi-rradc.ko
insmod /monterey_charger.ko
cat /sys/class/power_supply/monterey-usb/uevent
check-battery
```

### Rebuild and check on a computer

Run these commands from the kernel repository. Set `busybox` to a static
arm64 BusyBox executable with the ash shell, installer, setsid, stty and
module tools. The test uses an arm64 GCC cross compiler with Linux userspace
headers, dtc, Python with libfdt,
dtschema, gzip and QEMU's arm64 system emulator. Use a separate output
directory for this small configuration. It starts from Linux defaults and
selects the drivers needed for this test. The full Steam Frame configuration
is for later userspace testing.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/kernel"
testdir=tools/testing/overpressure/monterey
dtb="$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc.dtb"

make KCONFIG_ALLCONFIG="$PWD/arch/arm64/configs/monterey.config" alldefconfig
make -j4 Image.gz modules
make CHECK_DTBS=y qcom/msm8998-oculus-monterey-pvt-sdc.dtb
"$testdir/check-board.py" --pvt-sdc "$dtb"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/run-fan.sh" "$KBUILD_OUTPUT" "$busybox"
```

The board check compares the compiled description with the 4.4 snapshot.
It checks memory coverage and overlaps, board IDs, storage, USB mode, button mappings,
display wiring, battery monitoring, all six fan sensors and the CPU speed tables.

The emulator boots the same kernel on a virtual ARM computer with its own
hardware description. The [fan test](fan.md#automatic-control) supplies
simulated sensor readings, fan pulses and a way to measure the speed
command. The USB test measures both virtual CPUs and checks the configured
default speed control. It adds a simulated USB cable and a test client to
a separate copy of the temporary filesystem. The client asks the shell
for the running Linux version and checks the reply before shutting down.
A pass proves the shell and USB serial software work together in the emulator.
Only a headset can test the real power supplies, memory layout, USB port and
bootloader.

### What worked on the second Quest

On 22 December 2026, fastboot reported `Monterey (pvt-SDC)` and an unlocked
bootloader. [Both USB tests](pvt-sdc-boot.txt) returned the Linux version
and all eight cores. The first run used a separate restart helper in RAM.
The second included the same helper as `return-to-fastboot`. Both returned
to the bootloader on slot B with unchanged retry counts. No slot was
flashed or switched. These were warm starts.

The [first two cold starts](pvt-sdc-cold-boot.txt) also worked. With USB unplugged,
we selected Power off in the headset menu, waited ten seconds, then held
Volume Down and Power until the menu appeared. We reconnected USB and loaded
the same temporary image from the computer. Linux saw all eight CPU cores
and recorded both the press and release of the power button. The USB shell
returned the headset to fastboot with the same slot and retry counts.
We skipped the third run. We have since recovered the boot menu after a
display test crashed. We still need to confirm Horizon reaches its home screen.

For this PVT unit, the computer used Android's mkbootimg and unpack_bootimg
34.0.5 plus magiskboot 28.1 on PATH to build and verify the temporary image.
This command only produces a file on the computer.

```sh
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc "$KBUILD_OUTPUT/monterey-pvt-sdc.img"
```

The first three transfers ended in fastboot error `00000050`. After
restarting directly into the bootloader, the same signed image that failed
on the third attempt started successfully with `fastboot boot`. The cause
of the earlier rejection is unknown. Check the board and recovery path
before attempting another test. Never use the test image as an installed OS.

The kernel warned about image alignment, a refused processor power mode
and the lack of an initial console. The USB shell starts later and worked
in every test. There was no previous console log in persistent RAM on the
second run. Long-term cooling, sleep and crash recovery still need testing.
