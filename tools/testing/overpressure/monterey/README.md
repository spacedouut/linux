# Oculus Quest 1 · Samsung PVT and PVT B

This is an ARM64 host build and an initramfs smoke test. The default device trees leave
UFS and display takeover disabled. Do not boot these outputs on a headset.
An inherited display can remain lit at an unsafe brightness. There is no
thermal or panel safety validation in this test.

Reserving splash memory does not blank a panel left running by the bootloader.
Trees without a display driver hold TLMM 8 and 9 physically low using a GPIO
hog. The display and display plus Wi-Fi trees must instead leave those lines
to the built-in Lightman driver. Check the exact DTB being packed. On a bench,
verify the reset levels and optical blanking through clock cleanup, the test
and return to the bootloader. The DT check cannot verify light output or
control what happens before TLMM probes or after the bootloader takes over.

## Build

Run from the kernel root with an AArch64 cross compiler, the usual kernel
build dependencies, QEMU for aarch64 and a static ARM64 BusyBox. Use a
separate output directory. The fragment uses alldefconfig, not the full
Steam Frame configuration. SPMI in this tree needs CONFIG_DEBUG_FS to build.

```bash
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="${KBUILD_OUTPUT:-$PWD/../out/kernel}"
mkdir -p "$KBUILD_OUTPUT"
make KCONFIG_ALLCONFIG="$PWD/arch/arm64/configs/monterey.config" alldefconfig
make -j4 Image.gz qcom/msm8998-oculus-monterey-pvt{,-b}-sdc.dtb
tools/testing/overpressure/monterey/qemu.sh "$KBUILD_OUTPUT" "$MONTEREY_BUSYBOX"
```

Set `MONTEREY_BUSYBOX` to the absolute path of the BusyBox executable.
The test boots the actual Image on QEMU virt with a temporary initramfs.
It creates and links the NCM and ACM functions used by
[Quest1-SteamOS init](https://github.com/nicolas-riera/Quest1-SteamOS/blob/bc10346afe363385cd3daf7be8109496c3ac1858/initrd/init#L76-L100).
QEMU supplies its own device tree. This tests neither the Qualcomm USB
controller nor physical enumeration. No headset or disk is attached.

## Verify the board files

Use Python with pylibfdt and the published
[Quest 4.4 source](https://github.com/facebookincubator/oculus-linux-kernel/tree/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus).
Set `OCULUS_KERNEL` to that checkout. The following commands also work with a
private live DTB in place of the matching reference. Keep captures local.

```bash
set -eo pipefail
d="$OCULUS_KERNEL/arch/arm64/boot/dts"
q="$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom"
for variant in pvt-b-sdc pvt-sdc; do
    ref="$KBUILD_OUTPUT/vs1-$variant.dtb"
    cpp -nostdinc -I "$d" -I "$d/include" -undef -D__DTS__ -x assembler-with-cpp \
        "$d/oculus/vs1-$variant.dts" | dtc -q -I dts -O dtb -b 0 -i "$d/oculus" -o "$ref"
    tools/testing/overpressure/monterey/check-board.py "$ref" \
        "$q/msm8998-oculus-monterey-$variant.dtb"
done
```

Both boards use SoC ID 319 revision 0x20001. The bootloader selects PVT B
with board ID 8/0x0c and PVT with 8/0x0e. Use the actual reg properties in
`vs1-reserved-memory.dtsi`. Some 4.4 node names still contain older addresses.
The single excluded firmware range spans several 7.2 reservations including
SMEM. The 36 MiB splash starts at 0x9d600000 in source and 0x9d400000 in a
live PVT B tree. Reserve their 38 MiB union until scanout ownership is known.

The initial USB path uses the MSM8998 QUSB2 PHY in peripheral mode only.
With the SuperSpeed PHY off, use UTMI for the PIPE clock. The 4.4 MSM8998
tree wires L1, L2, L12 and L24. Its QUSB2 driver requests 2.4 V to 3.088 V
on L24 before switching to the 3.088 V operating point. The 7.2 driver
only enables L24, so use the operating voltage throughout. Hold L2 at
1.2 V during bring-up because the 7.2 PHY lacks the downstream VDDA12
vote. Revisit that extra power draw when adding suspend support.

## Optional Samsung audio test

The audio trees for PVT and PVT B enable LPASS and the CM7104, keeping
display takeover and UFS disabled. Select only the tree matching the
headset. Use the reference DTBs above for the board checks.

```bash
cat arch/arm64/configs/monterey{,-audio}.config > "$KBUILD_OUTPUT/audio.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/audio.inputs" alldefconfig
grep -qx 'CONFIG_PM_OPP=y' "$KBUILD_OUTPUT/.config" || exit 1
make -j4 Image.gz qcom/msm8998-oculus-monterey-pvt-{b-sdc,sdc}{,-audio}.dtb
for variant in pvt-b-sdc pvt-sdc; do
    ref="$KBUILD_OUTPUT/vs1-$variant.dtb"
    prefix="$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-$variant"
    tools/testing/overpressure/monterey/check-board.py "$ref" "$prefix.dtb"
    tools/testing/overpressure/monterey/check-board.py --audio "$ref" "$prefix-audio.dtb"
done
```

The built-in drivers need the headset's own `adsp.mdt`, matching split
segments and `CM710X.bin` under `/lib/firmware/` at probe time. Keep the
initramfs private. Check ADSP startup, the codec ID and firmware version,
the Quest 1 card in `/proc/asound/cards` and the absence of LPASS faults.
Both jack inputs feed one Headphone Jack control. Verify each socket and
both together, including unplug events.

On an authorized off-head bench, keep `monterey.bench_output` at its
default of false. Verify amplifier enables 51 and 54 remain low. With no
audio server running, run `audio-smoke.sh --playback-only CARD_NUMBER`
as root with ALSA utilities and timeout installed. This sends two seconds
of silence to PCM 0 without opening capture. The test uses the hardware
control and PCM devices directly so a small initramfs needs only the ALSA
`ctl.hw` and `pcm.hw` definitions. During playback, check that
`/proc/asound/cardN/pcm0p/sub0/status` reports RUNNING with an advancing
`hw_ptr`. At 48 kHz each 960-frame period takes 20 ms.

For duplex, use `audio-smoke.sh CARD_NUMBER` first on a fresh boot without
tracing. Use ALSA utilities with `--fatal-errors`, procfs and awk. The
test starts five seconds of muted mono capture and overlaps two seconds
of stereo silence, then repeats with playback first. It requires both
streams to run together, the surviving hardware pointer to advance after
the shorter stream closes and all four processes to exit successfully.
Repeat across cold boots and after suspend and resume. No capture is saved.

Both directions use MultiMedia1 on PCM 0 at 48 kHz S16_LE with 960 frames
per period and four periods, matching the SteamOS PipeWire nodes. Each
open uses its own Q6ASM session. Primary MI2S stays stereo in both
directions. This test cannot verify audible output or microphone levels.

### SteamOS mixer checks

The Quest 1 card still identifies as Monterey. Use `amixer -D hw:0`
with the actual card number. Do not run the stock 4.4 startup sequence.
The 7.2 card boots its own ADSP and has no legacy EQ or gain controls.

Use `audio-smoke.sh --steamos-mi2s CARD_NUMBER` separately on an idle,
output-locked boot with the default S16_LE format. It checks both output
lockouts and muted switches, changes the shared format, repeats duplex,
rejects a live format change and restores S16_LE.

For a manual test, set both `PRIM_MI2S_RX Format` and `PRIM_MI2S_TX Format`
to `S24_3LE` and both matching `Channels` controls to `Two` to test the
SteamOS bus settings. The format controls refer to a single clock. A
change while open must fail with EBUSY. Check both directions again
with the silent test. Expect 3.072 MHz on GPIO65, 48 kHz on GPIO66
and 24 data bits in each 32-bit slot. The Q6 back end calls this
S24_LE. The PCM 0 client still sends S16_LE. Restore the default
`S16_LE` while idle and verify 1.536 MHz.

Use `Speaker Switch` or `Headphone Switch` with paired values only.
Both represent manual requests. A disable cancels Auto or the matching
request. Both enables must fail on a locked boot. `Mic Switch` mirrors
`Mic Capture Switch` and remains off for these tests. Check that a
mixed pair fails without changing the route. Test each jack using
`iface=CARD,name=Headphone Jack`. Leave automatic routing, software
gain, EQ and any microphone enable to the session.

## Optional Samsung display test

Use `pvt-b-sdc` for 8/0x0c or `pvt-sdc` for 8/0x0e. Both inherit the same
display wiring from Meta's `vs1-dvt.dtsi` in the 4.4 source linked above.
Package only the matching display DTB. Other targets share its bootloader
IDs. Both display variants leave storage disabled. Run these host checks
before considering a separate, supervised RAM test.

```bash
cat arch/arm64/configs/monterey{,-display}.config > "$KBUILD_OUTPUT/display.config"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/display.config" alldefconfig
variant=pvt-sdc # or pvt-b-sdc
dtb=msm8998-oculus-monterey-$variant-display.dtb
make -j4 Image.gz "qcom/$dtb"
make -j4 CHECK_DTBS=y "qcom/$dtb"
tools/testing/overpressure/monterey/check-board.py --display \
    "$KBUILD_OUTPUT/vs1-$variant.dtb" "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$dtb"
tools/testing/overpressure/monterey/qemu.sh "$KBUILD_OUTPUT" "$MONTEREY_BUSYBOX"
```

The host, PHY, panel, SMMU and regulator drivers must be built in. Firmware
can leave both panels scanning from the splash region. Delay SMMU attachment
until the driver takes ownership and reset MDSS. Use PLL0 for both links as
in Meta's [split DSI clock setup](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/video/fbdev/msm/mdss_dsi.c#L375-L400).
Acquire the four supplies with a combined 64 mA request on L14, assert both
active-low resets, wait 10–15 ms and release the supplies. AVDD follows
[the two panel requests](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/regulator/ovr-oled-avdd-regulator.c).
The 1.8 V AVDD descriptor represents the control circuit. Leave the inherited
boost settings alone. The Samsung board's WLED node is disabled in 4.4.

The [Lightman command table](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/dsi-panel-sdc-lightman-video.dtsi)
sets full drive on startup. Start each prepare at zero to avoid a bright
first frame. Nonzero requests require an active panel. Userspace can set
the one-byte shared backlight after committing a black framebuffer. The base display fragment leaves legacy scanout off.

### Legacy SteamOS display

Append `monterey-mdss.config` after the display fragment. Keep fbcon,
DRM fbdev emulation and LED triggers off. This adds the LP64 subset used
by Nicolas’ splash and Monado at bc10346afe36. Check `/dev/fb0`,
`vsync_event` and `/sys/class/leds/lcd-backlight/brightness`. The two
1440×1600 layers use pipes 64 and 128. Validate a black unblank before
any brightness request. Check fences, vblank polling, split PCC gains,
blank, reopen and native DRM master handoff separately.

Both native and legacy backlights start dark and accept explicit writes
from 0 to 255. Nicolas’ compositor defaults to a drive of 255 even at
low software gain. For off-head bring-up, keep the test at 1/255 and
verify blanking before and after. Only a physical check can establish
eye order and light output.

### Private A540 address spaces

Append `monterey-gpu-vm.config` after the display fragment for privileged
tests. No stock DT enables this. Use a GPU tree with the unit's own
calibration, rail and ZAP reservation. Include `msm8998-adreno-smmu.dtsi`
after the SoC definition. The driver must reject missing split translation
and failed table readback. It uses one ring and one TTBR0 per open. Check
two clients alternating the same virtual address with different contents,
idle and reopen, and error fences after reset. Raw command streams remain
privileged. This does not establish isolation for untrusted clients.

Leave `msm.a540_gpmu` off. This separate experiment requires all seven
calibrated OPPs and the memory accelerator. The power table protocol comes
from Meta 6929f734ce0e, `drivers/gpu/msm/adreno_a5xx.c`.

During a separately authorized off-face test, verify both DSI hosts bind
before unused clock cleanup. Check that the CRTC is inactive and resets
8 and 9 are low. Check both lenses externally. Stop on any unexpected light,
deferred dependency, IOMMU fault or clock warning. For the first modeset,
use an atomic test-only commit first, an all-black 2880×1600 buffer and
automatic disable. Verify the request pair (5 and 133), gate (25), both
resets and rail votes through enable and disable. Confirm the second link
uses PLL0 and inspect shutdown for stuck byte and pixel clocks. Count
consecutive vblank events with an active subscription. QEMU and a successful
atomic commit cannot establish optical output or refresh cadence.

## Optional SteamOS storage test

Only the explicit `pvt-b-sdc-ufs` target enables UFS. It has the **same
bootloader IDs** as the PVT B RAM test. Never bundle both. Keep this build
off hardware. Enabling UFS can permit writes, and the installed initrd can
change userdata, boot images and slot state.

The host uses PM8998 L20, L26 and S4, and the QMP PHY uses L1 and L2, as in
Meta's `msm8998-mtp.dtsi`. The 7.2 PHY lacks 4.4's reference clock supply
vote. Hold L26 on for now and verify power draw before testing suspend.
The optional device reset line is unverified. The MSM8998 pin controller
does not expose pin 153 as a GPIO.

Use the same build environment as above. Set `QUEST1_STEAMOS` to
[Quest1-SteamOS](https://github.com/nicolas-riera/Quest1-SteamOS/tree/bc10346afe363385cd3daf7be8109496c3ac1858).
The storage test also needs e2fsprogs and dosfstools on the host. The
BusyBox build must include losetup and support installing applet links.

```bash
set -eo pipefail
cfg=arch/arm64/configs
sed '/^# CONFIG_SCSI is not set$/d' "$cfg/monterey.config" |
    cat - "$cfg/monterey-steamos.config" > "$KBUILD_OUTPUT/steamos.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/steamos.inputs" alldefconfig
target=msm8998-oculus-monterey-pvt-b-sdc-ufs
make -j4 Image.gz "qcom/$target.dtb"
testdir=tools/testing/overpressure/monterey
"$testdir/check-board.py" --ufs "$KBUILD_OUTPUT/vs1-pvt-b-sdc.dtb" \
    "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$target.dtb"
"$testdir/qemu.sh" "$KBUILD_OUTPUT" "$MONTEREY_BUSYBOX" \
    "$QUEST1_STEAMOS/initrd/rootsel.sh"
```

Build the 4.4 reference DTB in the previous section first. QEMU mounts a
temporary ext4 image on a loop device and runs the supplied `q1_select` and
`q1_mount` against a synthetic versioned install. It checks shared directories,
a read-only VFAT image, a tmpfs-backed overlay, firmware loader controls,
zstd zram selection and v1 cpuset and CPU mounts. The systemd file is an empty
executable marker. This stops before starting PID 1 from disk. Actual UFS
discovery, the installed OS and headset peripherals still need separate tests.

For a separate RAM test with delayed Qualcomm host discovery, see the
[staged UFS probe](ufs-probe.md).

### ARM64 instruction compatibility and standby

Steam and SteamVR use instructions that Kryo 280 does not implement. The
SteamOS fragment selects the EL0 LSE and LDAPR emulator, ported from
`Quest1-SteamOS` at `bc10346afe36` (`kernel/lse_emul.c` and
`kernel/lse-fast-undef.patch`). The hardware capability bits stay unchanged.
The same fragment enables RTC alarms, wake locks and the freezer used by
`device/holo-frame-mode.sh`. Both PMIC key devices report `qpnp_pon` so
the session discovers them by name.

For a QEMU-only build, append `CONFIG_RTC_DRV_PL031=y` to
`steamos.inputs` before running the configuration and build above. Use a
cross compiler with static ARM64 libc and pthread support for this test.

```bash
"$testdir/qemu.sh" --runtime "$KBUILD_OUTPUT" "$MONTEREY_BUSYBOX" \
    "$QUEST1_STEAMOS/initrd/rootsel.sh"
```

The virtual Cortex-A72 must trap the instructions. The test checks the
kernel emulation counter, contended atomics, mixed LL/SC and LSE across
processes, register pairs, fault signals
and an unrelated undefined instruction. It then exercises device suspend
callbacks and wakes from suspend-to-idle using the virtual RTC. This does
not verify PM8998 wake, SyncBoss proximity, power collapse or battery drain.

### QEMU UFS discovery

For a virtual controller test, add the following three test-only settings
to `steamos.inputs` before running the storage configuration and build.
Use QEMU with the `ufs` and `ufs-lu` devices, plus an `sfdisk` supporting
`--sector-size`. The test creates a temporary 64 MiB GPT disk with a single
32 MiB partition named `userdata`.

```bash
printf '%s\n' CONFIG_PCI=y CONFIG_PCI_HOST_GENERIC=y CONFIG_SCSI_UFSHCD_PCI=y \
    >> "$KBUILD_OUTPUT/steamos.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/steamos.inputs" alldefconfig
make -j4 Image.gz
"$testdir/qemu.sh" --ufs "$KBUILD_OUTPUT" "$MONTEREY_BUSYBOX" \
    "$QUEST1_STEAMOS/initrd/rootsel.sh"
```

The guest must discover exactly one `PARTNAME=userdata` on the first scan,
mount it through the SCSI disk driver and pass the same root checks. This
exercises the generic UFS stack through PCI. Qualcomm's platform controller,
PHY, regulators and bootloader timing are outside the simulation.

## PVT B WCN3990 RAM test

The opt-in Wi-Fi tree keeps the Samsung display handoff and leaves UFS
disabled. Use the same build environment and PVT B reference DTB as above.

```bash
cfg=arch/arm64/configs
cat "$cfg"/monterey{,-display,-wifi}.config | awk '!seen[$0]++' \
    > "$KBUILD_OUTPUT/wifi.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/wifi.inputs" alldefconfig
target=msm8998-oculus-monterey-pvt-b-sdc-display-wifi
make -j4 Image.gz "qcom/$target.dtb"
tools/testing/overpressure/monterey/check-board.py --wifi \
    "$KBUILD_OUTPUT/vs1-pvt-b-sdc.dtb" \
    "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$target.dtb"
```

Meta's 4.4 ICNSS driver and the board's regulator overrides supply the
four rail limits. The 7.2 tree uses ath10k SNOC and the modem WLAN
protection domain. Keep these inputs private and paired to the headset.

- Under `/lib/firmware/qcom/monterey/`, supply its MBA, split modem image
  (`modem.mdt` and referenced segments) and `wlanmdsp.mbn`.
- Under `/lib/firmware/ath10k/WCN3990/hw1.0/`, supply linux-firmware's
  `firmware-5.bin` metadata. For the PVT B unit with QMI board ID 0xff,
  the stock daemon selected `bdwlan.bin`. Use that file as `board.bin`
  only after confirming the selection. Include the signed regulatory
  database and its signature under `/lib/firmware/`.

The modem stays offline until userspace starts it. In a dedicated test
initramfs, verify storage is absent and supply volatile remote storage,
TFTP and DIAG over QRTR before starting the modem once. Keep automatic
recovery disabled for the experiment. On PVT B, ANOC2 reported reads at
IOVA zero on stream 0x1900 during firmware startup and WLAN power-down.
Keep translation enabled and check for faults during traffic separately.
Verify negotiated SAE, gateway traffic, reassociation with WPA2 and
explicit disconnect and reconnect. QEMU cannot exercise this radio.

## Optional PVT and PVT B CPU scaling and fan test

Use only the matching Samsung cooling DTB, the cooling fragment and a
RAM-only initramfs. These variants enable OSM, CPRh and both cluster
power managers. They leave UFS, display takeover and the radio disabled.
Build the 4.4 reference DTBs as above.

```bash
cat arch/arm64/configs/monterey{,-cooling}.config > "$KBUILD_OUTPUT/cooling.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/cooling.inputs" alldefconfig
for opt in ARM_QCOM_CPUFREQ_OSM QCOM_CPRH CPU_FREQ_THERMAL QCOM_TSENS \
           QCOM_PMI8998_BATT_INFO LEDS_QCOM_LPG SENSORS_PWM_FAN MONTEREY_THERMAL; do
    grep -Fx "CONFIG_$opt=y" "$KBUILD_OUTPUT/.config" || exit 1
done
make -j4 Image.gz qcom/msm8998-oculus-monterey-pvt-{b-sdc,sdc}{,-cooling}.dtb
tests=tools/testing/overpressure/monterey
for variant in pvt-b-sdc pvt-sdc; do
    ref="$KBUILD_OUTPUT/vs1-$variant.dtb"
    prefix="$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-$variant"
    "$tests/check-board.py" "$ref" "$prefix-cooling.dtb"
    "$tests/check-cooling.py" "$ref" "$prefix-cooling.dtb"
    "$tests/check-cooling.py" --inactive "$ref" "$prefix.dtb"
done
```

For stationary PVT Samsung (0x0e), check cooling first with the CPU
clock controllers, CPRh and SAWs disabled. Use the same kernel for both
stages and the matching RAM-only initramfs.

```bash
make qcom/msm8998-oculus-monterey-pvt-sdc-fan.dtb
fan="$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-fan.dtb"
"$tests/check-board.py" "$KBUILD_OUTPUT/vs1-pvt-sdc.dtb" "$fan"
"$tests/check-cooling.py" --fan-only "$KBUILD_OUTPUT/vs1-pvt-sdc.dtb" "$fan"
```

Include `cooling-sample.sh` in the RAM initramfs. With proc and sysfs
mounted, run `sh /cooling-sample.sh` once per second. Each tab-separated
record contains uptime, field name and value. Require an end record,
one pwmfan, all twelve distinct zones and the expected policies. Reject
missing fields and ERR values. Compare successive fan IRQ counts and
confirm real airflow independently.

With this fan DTB expect no CPUFreq policies and full duty throughout.
Verify the observations below before using the cooling DTB, which programs
both CPU clusters even with the default ceiling. Check both policies at
300000 kHz and full fan duty before requesting any higher limit.

The checker compares the four-core rows for every speed bin with
Meta's frequency and voltage corner tables. It also checks the CPU
cooling maps, PMIC pin, PWM period, tachometer and L19 supply. It
cannot verify the actual fuse values, clock transitions or airflow.

The fan uses Meta's running levels 120 and 255 and stays on when the
display blanks. The high trips are 85 °C on all eight CPUs, both GPU
sensors and memory, and 48 °C on the battery. The kernel requests full
duty and caps both CPU policies at 300 MHz by default. For a separate
boot, `thermal_sys.monterey_max_khz=364800` permits the first step on
each cluster after five distinct good tachometer samples and valid
cooling bindings. This also permits the fan to drop to 120. The setting
is read-only at runtime. Each policy rounds down to a supported frequency,
with upper bounds of 1900800 and 2208000 kHz respectively. A missing
sensor or stalled fan reinstates the cap. Reported CPUFreq rates reflect
requested LUT rows. They do not measure the actual clocks.

On an authorized off-head bench, verify airflow first. Check the
`pwmfan` hwmon device's `pwm1` and `fan1_input`, the twelve thermal
zones in millidegrees Celsius and both CPUFreq policies. Compare pack
temperature with the same unit's 4.4 readings. The driver reads the
existing battery gauge without starting the charger. Do not run the
legacy fan override scripts. Stop on implausible feedback or unexpected
heating. Test loss of cooling only in simulation.

### Isolated PVT B CPU trials

The integrated PVT B SDC (8/0x0c) RAM test also accepts a pair in
`thermal_sys.monterey_max_khz`, in policy 0, policy 4 order. Leave the
default at 300000. Each pair below is for a separate supervised boot.
Use the timed isolated handoff only. Do not use on PVT (0x0e).

| CPU0 kHz | CPU4 kHz |
| --- | --- |
| 364800 | 345600 |
| 672000 | 652800 |
| 1036800 | 1056000 |
| 1478400 | 1574400 |

The last pair is bounded by Quest1-SteamOS `bc10346afe36`,
`device/q1-steamos-manager.py` Powersave. A scalar 1574400 would also
permit 1555200 on CPU0. All rows exist in Meta `6929f734ce0e`,
`arch/arm/boot/dts/qcom/msm8998-v2.dtsi` for every speed bin.
The existing OSM driver determines the actual available rows on each unit.

The paired test retains the normal cooling checks and tightens the
tachometer minimum to 1500 RPM. It requires positive readings below
55 °C on silicon and 36 °C on the pack, where Nicolas' `kernel/fan-curve.patch`
starts increasing duty. These are conservative test limits. The normal
fan governor and all thermal trips stay in place. Expect five distinct
good tach samples before either ceiling can rise, including after a fault.
On a failed check stop the trial even if the limits recover. Verify real
airflow and the 300 MHz baseline separately before any increase. Never
induce heat or a physical fault.

## Optional battery diagnostics on a cooling image

Append `arch/arm64/configs/monterey-battery.config` to the cooling inputs
before alldefconfig. Verify POWER_SUPPLY and QCOM_PMI8998_BATT_DIAGNOSTICS
are built in and CHARGER_QCOM_SMB2 is off. Run the same DT checks above.
Use only a supervised RAM test with storage disabled and no standby or
charger services. A missing charger status can look like unplugged power.

Read `/sys/class/power_supply/battery/{capacity,temp}` repeatedly. Compare
with the same headset under comparable conditions on 4.4. Capacity is the
hardware monotonic percentage without software full or empty overrides.
Temperature is in tenths of a degree Celsius, rounded from the existing
quarter-degree sample. Compare with `battery-thermal` in millidegrees
(allow 50 m°C for rounding between simultaneous samples). The 4.4 gauge
rounds to whole kelvins first. Check for errors, stale values and jumps.
A successful read proves neither profile validity nor safe charging.

Append `monterey-power.config` after battery diagnostics for read-only
SMB2 reporting. The battery exposes status, voltage and signed current.
USB and DC distinguish cable presence from valid input power. USB
`current_max` reports the programmed input limit. The primary FCC and FV
registers cannot determine the combined current with SMB138x. No profile
is uploaded, cable current negotiated or charger setting changed.

## CPU limits monitor

Append `monterey-lmh.config` after the cooling inputs for LMh. Only the
two explicit `-cooling-lmh` variants enable the controller. Compare both
against the matching 4.4 references without heating a device.

```bash
for variant in pvt-b-sdc pvt-sdc; do
    target="msm8998-oculus-monterey-$variant-cooling-lmh.dtb"
    make "qcom/$target"
    tools/testing/overpressure/monterey/check-cooling.py --lmh \
        "$KBUILD_OUTPUT/vs1-$variant.dtb" "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$target"
done
```

The driver waits for the OSM policy, then requests thermal, reliability
and current control via SCM. The arm, release and upper points follow
Meta 6929f734ce0e, `drivers/thermal/msm_lmh_dcvs.c`. Checking the DT
does not demonstrate firmware acceptance or automatic throttling.

## Optional PVT B SteamOS Venus test

Append `arch/arm64/configs/monterey-venus.config` to the integrated fragment
and select `qcom/msm8998-oculus-monterey-pvt-b-sdc-steamos-venus.dtb`.
Pass the same private calibration directory to DTC for this target.
The decoder and encoder request video32 and video33 respectively. Their
native Qualcomm Venus card names keep legacy msm_vidc translation off.

Before built-in probe supply this unit's split `venus.mdt` and matching
`venus.b02`, `venus.b03` and `venus.b04` from its modem image under
`/lib/firmware/qcom/monterey/`. Verify the extended private inventory
with `check-firmware.py --early --venus --manifest` and use `--venus`
on both `check-integrated.py` and `test-integrated.py` with the resolved
config, DTB and matching reference. The default DT check rejects an active
codec. These checks cannot establish firmware acceptance or streaming.
H.264 encoding requires HFI 3.x transform property support.
