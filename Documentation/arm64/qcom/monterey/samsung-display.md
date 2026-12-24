# Quest 1 Samsung screens

Both Samsung board files in the 4.4 kernel describe the same screen wiring,
startup commands and video mode. The working PVT B headset selected Samsung
on both display links at startup. Its framebuffer reported 2880 × 1600 at
72 Hz. The second headset, a Samsung PVT, also selected Lightman on
both links. Linux 7.2 displayed a different test picture in each lens.

## First picture on the headset

The bootloader left both screens running. Linux drew into the memory
they were already reading. Looking through each lens confirmed an upright
teal L on the left and an upright orange R on the right. Both arrows
pointed up. The bootloader already rotated both pictures in hardware.

In the [two RAM tests](pvt-sdc-display.txt), the CPU wrote and read back
all 4,608,000 pixels, then restored and checked the original picture.
Both display counters advanced by 360 frames in about five seconds,
consistent with 72 Hz. This measures the display controller repeating
a static picture. We haven't measured the speed of drawing new frames.

Use the Samsung PVT `test10-eyes` RAM image. The earlier test10 image
has the same kernel version but lacks this command. At the USB prompt,
run `show-eyes` for 15 seconds or `show-eyes 5` for five seconds.
The allowed range is 1 to 90 seconds. That image draws only on request.

Starting with the revised test45, RAM images without native display
control run `show-eyes --black` once at startup. This replaces the
boot logo with black pixels so it does not stay on the OLEDs during
USB tests. It leaves the displays powered. The regular pattern test
restores whatever picture it found, including black. Check `dmesg`
for the pixel readback result. If the board or running display paths
do not match, the logo can remain visible. USB recovery still works.

The [test program](../../../../tools/testing/overpressure/monterey/display/show-eyes.c)
checks the board, reserved memory and both running display paths. It
reads the display registers without writing them. It only writes pixel
data in the reserved buffer starting at 0x9d400000. Each row contains
2,880 four-byte pixels. The first half of each row reaches the left eye.
The two hardware inputs read the halves in reverse order, so use the
observed lens mapping when testing a new display setup.

The Samsung panel driver and Snapdragon display driver stayed disabled
during this first test.

## Linux control of both screens

On the Samsung PVT, Linux can start both 1440 × 1600 displays at 72 Hz,
turn them off and start them again. The [headset log](pvt-sdc-native-display.txt)
records each attempt. The first visible pictures were upside down in the
correct eyes. The bootloader set bits 13 and 14 in both display pipes
(0x80006000), reversing both axes. The native test initially did neither.

A running frame counter alone didn't mean the OLEDs lit up. In test17
each controller counted 360 frames in five seconds while both lenses
stayed dark. Neither panel had requested power. In test18 we let the DSI
clock stop between transfers and sent the sleep commands before stopping
video. Both panels requested power and the shared supply switched on,
off and back on. The sleep commands completed on both sides.

In test19 both connectors reported their mounting as `Upside Down`.
The [test program](../../../../tools/testing/overpressure/monterey/display/cycle-panels.c)
asked the display hardware to rotate each picture by 180 degrees.
The wearer confirmed the upright L on the left and R on the right.
Both eyes counted 360 refreshes in each five-second run. Power requests
and the shared supply enable went low between runs and after the test.
Both display engines ended inactive. This worked without the extra power
status reads in test18.

The wearer also checked sharpness and found the picture clear. The CPU
drew each picture once. The later [GPU stress test](gpu.md#gpu-and-screen-stress-test)
kept both panels running for four minutes.

### Why the order matters

When Linux starts, the bootloader may still be reading the picture from a
physical address. In the Quest 4.4 source at `6929f734ce`,
`drivers/video/fbdev/msm/mdss_mdp.c` delays attaching the display to the
IOMMU until the boot picture handoff ends. The IOMMU translates addresses
for hardware that reads memory. Changing those addresses while the display
is still reading the picture can interrupt it.

The experimental PVT board keeps the 36 MiB picture buffer reserved.
It uses `iommu-defer-attach` so Linux can reset the display controller
before the DRM driver sets up its own address space. The standard USB
image leaves the display controller alone.

The 4.4 board also sets `qcom,skip-init` in
`arch/arm/boot/dts/qcom/msm-arm-smmu-8998.dtsi`. The old driver skips
clearing the hardware's translation settings. The 7.2 driver still runs
its own reset. The diagnostic log shows that reset returned successfully.
The original USB loss happened before we had a log, so its cause is
unconfirmed.

We first tried requesting a direct mapping for the boot picture during
the delay. QEMU confirmed that Linux read the requested address and size.
On the headset this failed with `-ENODEV`. This memory driver only sets up
its page tables when the device attaches. Dropping the early request let
the driver register. USB stayed up through both tests.

### Build the experimental image

To build the experimental image, use the [USB test tools](README.md)
from the kernel root. These commands only build and test on the computer.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/handoff"
testdir=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config > "$KBUILD_OUTPUT/fragment"
cat "$testdir/panels.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules
make CHECK_DTBS=y qcom/msm8998-oculus-monterey-pvt-sdc-panels.dtb
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-panels "$KBUILD_OUTPUT/monterey-pvt-sdc-test25.img"
```

On a fresh boot of this experimental image, run `load-panels` once
at the USB prompt. It limits the memory driver test to the display,
checks that the driver actually took control, then starts the display
drivers. It runs `cycle-panels --check` to check both screens together
without requesting a picture. If setup fails, capture `dmesg` and
use `return-to-fastboot` to leave the test.

After a successful check, `cycle-panels` requests both pictures for
five seconds and switches both outputs off for three seconds, twice.
It checks the frame counters and that both outputs stop. A person still
needs to check both lenses for the right picture and a dark interval.
The pictures and times belong to the test program. Run
`return-to-fastboot` when done.

## Brightness

On the Samsung PVT, run `load-panels` once after booting test20 or later.
Then use [set-brightness](../../../../tools/testing/overpressure/monterey/set-brightness)
in the USB shell. For example, `set-brightness 128` sets both eyes to
128 on a scale from 0 to 255. The setting survives switching the screens
off and on. A new boot starts at the Samsung default of 255. These are
control values. We haven't measured light output in nits.

To repeat the [headset test](pvt-sdc-native-display.txt) after loading the
panels, run the following commands together in the USB shell.

```sh
set-brightness 255
cycle-panels & test_pid=$!
sleep 3
set-brightness 32
sleep 9
set-brightness 255
wait "$test_pid"
```

Both eyes dimmed during the first picture, went dark, came back dim and
brightened during the second picture. Each display counted 360 refreshes
in each five-second pass. The second link reported a pixel clock update
warning before the first picture. We saw that warning on earlier builds too.
Both outputs ended off. Run `return-to-fastboot` when done.

Linux exposes one control per panel under `/sys/class/backlight/`.
These OLEDs have no separate backlight. Each accepts command 0x51 with
one brightness byte, as in the 4.4 driver's `mdss_dsi_panel_bklt_dcs()`.
While asleep, each panel's driver saves the level without sending anything.
It uses that value in the startup sequence before switching the picture on.
The test command writes the two controls in sequence. Use the display
controls to power off the panels even if brightness is set to zero.

## Display clock warning

The bootloader drives both screens from one clock source. Linux 7.2
gives each display link its own source. The [hardware trace](pvt-sdc-native-display.txt)
caught Linux changing the second screen's pixel rate while its source
was off. The controller was still waiting for the change when Linux
gave up. The source started afterward and the next update worked.
That explains how a test could show 360 refreshes per eye and still
have a startup warning.

In Meta's 4.4 tree, `mdss_dsi_config_clk_src()` in
`drivers/video/fbdev/msm/mdss_dsi.c` selects PLL0 for both halves of
a split display. In the same directory, `dsi_link_clk_set_rate()` in
`mdss_dsi_clk.c` skips rate changes while the boot picture is active.
The 7.2 test drives two independent outputs and has already reset the
display hardware by the time it sets the rates.

The [DSI host](../../../../drivers/gpu/drm/msm/dsi/dsi_host.c)
sets the byte and pixel rates before enabling the link. The warning
comes from `update_config()` in the [clock driver](../../../../drivers/clk/qcom/clk-rcg2.c).
It polls the update bit 500 times. The [MSM8998 fix](../../../../drivers/clk/qcom/mmcc-msm8998.c)
asks Linux to run the pixel and byte clock sources while changing their
rates. The timeout and warning stay in place.

To check a fresh test25 RAM boot, run `load-panels`, `set-brightness 32`
and `cycle-panels`. Check the log even when both cycles pass.

```sh
dmesg | grep -Ei "rcg didn't update|PLL.*lock failed|WARNING: drivers/clk"
```

Expect no matches. Reboot between tests to exercise the first takeover.
The earlier failure was intermittent and occurred on the first start.

## Two screens in QEMU

All three QEMU boots passed. The [last recording](qemu-display.txt)
includes the commands and image checksums. The ARM64 guest shows an L
and an R, each with an up arrow, circles, color bars and a grid.
Both virtual screens use the panel driver's
1440 × 1600 mode at 72 Hz. QEMU captured all 2,304,000 pixels per eye
exactly as the guest drew them. The refresh rate is a setting. This
test doesn't measure how many frames a real panel shows each second.

The [Samsung driver](../../../../drivers/gpu/drm/panel/panel-samsung-lightman.c)
starts once per eye. Each [simulated display controller](../../../../tools/testing/overpressure/monterey/display/mock-dsi.c)
records the commands it receives. We check all 39 startup and two
shutdown commands against the 4.4 tree, including the 88 compression
bytes calculated by Linux, the link speed mode and the minimum waits.
One early run caught a 119.9 ms shutdown wait. The driver now uses a
high-resolution timer for both 120 ms waits.

The test also checks brightness commands at 0, 1 and 255, rejects 256,
and verifies that the two panels can wake at different saved levels.
Changing the setting while off must send no commands or switch on power.

The test turns on the left screen first, deliberately rejects the
compression settings on the right, then retries. Expect one I/O error.
The left panel must stay out of reset and keep power during the failure.
We also try startup and shutdown in reverse order. The simulated pins
model a cold start with both panel requests high before power comes on.

The test boots twice. One boot starts with the supplies off. The other
starts with the supplies on and both reset pins high, like the bootloader
handoff. On the second boot it tests camera discovery before the first
picture, while Linux holds the panels in reset. On both boots it tests
discovery with both screens on. The real camera driver talks to
a [simulated SyncBoss](../../../../tools/testing/overpressure/monterey/display/mock-syncboss.c).
It checks the [shared power requests](cameras.md#shared-power-and-the-first-boot)
during discovery and again when the hub receives the release command.
It repeats the test with a failed ID read on the fourth sensor. Expect a
camera discovery error on that pass. The screen power and reset pins
must stay unchanged in both runs.

QEMU has no Snapdragon 835 display controller. The guest reads the mode
from each driver, checks that they agree and uses two virtual graphics
cards to [draw the pictures](../../../../tools/testing/overpressure/monterey/display/scanout.c).
The pixels bypass the actual compression hardware, panel flip and cables.
The physical test above checked the final picture. QEMU cannot verify
the wiring or whether the two physical links start together.

### Repeat the test

Use the [USB test tools](README.md) with QEMU's virtio GPU module, Python
libfdt and an ARM64 compiler with Linux DRM headers. Run these commands
from the kernel root. Keep this build separate from headset images.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/display"
testdir=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config > "$KBUILD_OUTPUT/fragment"
cat "$testdir/display.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image modules
"$testdir/run-display.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/run-cycles.sh" "$KBUILD_OUTPUT" "$busybox"
```

The second command runs the same two on/off cycles on two virtual outputs.
Each counted 360 frames in five seconds on both passes. This checks the
test program and Linux display interface. Only the headset has the real
display memory controller, panel cables and power supplies.

Look in the build directory for `left.png`, `right.png` and `display.log`.
The test compares the raw QEMU captures with the guest's RGB checksums.
To replay the command checks, run the following.

```sh
"$testdir/check-panel.py" --log "$KBUILD_OUTPUT/display.log"
"$testdir/check-panel.py" --log Documentation/arm64/qcom/monterey/qemu-display.txt
```

## Why the old default can mislead us

In the [running 4.4 device tree](live-fdt.dts), both controllers point to
an AUO screen through `qcom,dsi-pref-prim-pan`. The old driver's
`mdss_dsi_find_panel_of_node()` can select a different screen from the boot
arguments. Both Samsung and AUO settings ship in the same tree. Look for the
panel that the running driver selected before using any startup commands.

## What the old driver expects

| Setting | Samsung Lightman |
|---|---|
| Video | 1440 × 1600 per eye at 72 Hz, four data lanes per link |
| Horizontal timing per eye | 1440 visible, 250 front porch, 70 sync, 110 back porch, 1870 total |
| Vertical timing | 1600 visible, 10 front porch, 8 sync, 6 back porch, 1624 total |
| Compression | DSC, 8 bits per component, 8 compressed bits per pixel, 1440 × 16 slices |
| Reset | GPIO 8 and 9, high then low then high, 10 ms each |
| Frame sync inputs | GPIO 10 and 11 |
| Shared supplies | GPIO 35 for 1.8 V and GPIO 36 for 3.3 V |

Keep the horizontal flip in the Samsung startup commands. The bootloader
also rotates the image sent to each panel by 180 degrees.

## Shared screen power on Linux 7.2

The [new driver](../../../../drivers/regulator/oculus-monterey-avdd.c)
is built into `monterey-test2`. Both Samsung boards have the
[same wiring](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi).
Both standard USB board files leave the supply disabled.
The native display, GPU and combined camera boards enable it alongside both panels.
The packaging check verifies the expected state for each image.

The vendor driver in `drivers/regulator/ovr-oled-avdd-regulator.c` watches
GPIO 5 and 133. When both go high it drives PMI8998 GPIO 1 low and GPIO 25
high. When both go low it reverses those outputs. It leaves the outputs
alone when the inputs disagree. Its first enable also accounts for the
bootloader already powering the screens.

The port uses the [new binding](../../../devicetree/bindings/regulator/oculus,monterey-oled-avdd.yaml).
The active-low flag on the PMI pin replaces the old driver's manual inversion.
On first enable with `regulator-boot-on`, the driver waits for the input supply
and requests the on levels without first driving the outputs off. It assumes
the bootloader left the screens powered. On the PVT headset we saw
both requests high, PMI GPIO 1 low and GPIO 25 high. GPIO 35 and 36
were high, and both reset pins were high. These readings were taken
after Linux booted. They don't show the transitions during handoff.

Enabling the regulator lets the screens control the shared supply. Disabling
it drives both outputs to their off levels and ignores requests. Re-enabling
it checks both requests immediately. An optional overcurrent signal locks
the supply off for the rest of that driver instance. Neither Samsung board
file lists that signal.

When the bootloader leaves reset deasserted and all four supplies on,
the panel driver claims them before asserting reset. This keeps the
camera driver from turning off L14 under the other screen supplies.
The panel stays dark until a display client requests a picture. The
first startup reuses those requests. The first shutdown or driver
removal releases them. If no display client starts, the boot supplies
can therefore stay enabled while both screens are dark.

Each Samsung panel requests 32 mA on L14 and 300 mA each on AVDD,
VDDIO and VCI before enabling them in that order. For a cold supply the
driver waits 10 ms before AVDD, 5 ms after VDDIO and 10 ms after VCI.
It skips those waits on supplies already on. Shutdown holds reset for
10–15 ms before releasing supplies in reverse order. Just before each
release it sets the request to 80 µA for L14 and 100 µA for the others.
Only L14 forwards load changes to the power controller. The other three
drivers switch outputs and have no way to program a current request.

The old WLED node contains a 7300 mV target but is disabled on both revisions.
The 1.8 V value in the new binding describes the control interface. Neither
value tells us the voltage present at startup. The experimental image also describes
the 1.8 V and 3.3 V supplies and separate reset pins. The simulator cannot measure real voltages,
pin transitions during handoff or screen behavior.

## Test the supply in QEMU

Use the same tools and static BusyBox as in the [USB test](README.md).
These commands use a separate build directory for the simulated pins and
userspace control switches. Run them from the Linux source root.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/avdd"
make KCONFIG_ALLCONFIG="$PWD/arch/arm64/configs/monterey.config" alldefconfig
scripts/config --file "$KBUILD_OUTPUT/.config" -e GPIO_SIM \
    -e REGULATOR_USERSPACE_CONSUMER --set-str LOCALVERSION "-monterey-avdd-sim"
make olddefconfig
make -j4 Image
tools/testing/overpressure/monterey/run-avdd.sh "$KBUILD_OUTPUT" "$busybox"
```

The [test](../../../../tools/testing/overpressure/monterey/avdd-test)
boots the ARM kernel with two simulated regulators. It checks both output
pins in 20 cases, including opposite request orders, shutdown and restart.
The last case deliberately tries to turn the supply back on after a fault.
Expect an I/O error followed by `Monterey AVDD simulation passed`.

## Repeat the comparison

From the 7.2 kernel root, pass the two compiled **4.4** board files to
the [offline check](../../../../tools/testing/overpressure/monterey/check-panel.py).
It uses dtc and Python libfdt. No headset is needed.

```sh
tools/testing/overpressure/monterey/check-panel.py \
    "$vendor_dtbs/vs1-pvt-sdc.dtb" "$vendor_dtbs/vs1-pvt-b-sdc.dtb"
```

The check compares the screen commands, timing, wiring and power settings
with the saved PVT B tree. It also checks that the compression settings
sent to the Samsung screens agree with the processor’s settings. It cannot
identify a physically connected panel or measure a voltage.
