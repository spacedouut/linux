# Quest 1 Samsung screens

Both Samsung board files in the 4.4 kernel describe the same screen wiring,
startup commands and video mode. The working PVT B headset selected Samsung
on both display links at startup. Its framebuffer reported 2880 × 1600 at
72 Hz. We have only checked the second headset’s board revision so far.
Linux 7.2 now drives two virtual screens. We have yet to light up the
physical panels.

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

The test turns on the left screen first, deliberately rejects the
compression settings on the right, then retries. Expect one I/O error.
The left panel must stay out of reset and keep power during the failure.
We also try startup and shutdown in reverse order. The simulated pins
model a cold start with both panel requests high before power comes on.

QEMU has no Snapdragon 835 display controller. The guest reads the mode
from each driver, checks that they agree and uses two virtual graphics
cards to [draw the pictures](../../../../tools/testing/overpressure/monterey/display/scanout.c).
The pixels bypass the actual compression hardware, panel flip and cables.
We still need to check which panel is connected to each link, how the
bootloader leaves the power pins, and how the two links start together.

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
```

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

The panel commands also flip the image horizontally. Check left and right
with distinct patterns before assuming which cable serves which eye.

## Shared screen power on Linux 7.2

The [new driver](../../../../drivers/regulator/oculus-monterey-avdd.c)
is built into `monterey-test2`. Both Samsung boards have the
[same wiring](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi).
The supply stays disabled in both headset device trees.
The USB test checks that it stays disabled before packaging the image.

The vendor driver in `drivers/regulator/ovr-oled-avdd-regulator.c` watches
GPIO 5 and 133. When both go high it drives PMI8998 GPIO 1 low and GPIO 25
high. When both go low it reverses those outputs. It leaves the outputs
alone when the inputs disagree. Its first enable also accounts for the
bootloader already powering the screens.

The port uses the [new binding](../../../devicetree/bindings/regulator/oculus,monterey-oled-avdd.yaml).
The active-low flag on the PMI pin replaces the old driver's manual inversion.
On first enable with `regulator-boot-on`, the driver waits for the input supply
and requests the on levels without first driving the outputs off. It assumes
the bootloader left the screens powered. We still need to check that on the
second headset.

Enabling the regulator lets the screens control the shared supply. Disabling
it drives both outputs to their off levels and ignores requests. Re-enabling
it checks both requests immediately. An optional overcurrent signal locks
the supply off for the rest of that driver instance. Neither Samsung board
file lists that signal.

The old WLED node contains a 7300 mV target but is disabled on both revisions.
The 1.8 V value in the new binding describes the control interface. Neither
value tells us the voltage present at startup. Before enabling this on a
headset, verify the bootloader pin levels and integrate the other two supplies,
panel reset and display commands. The simulator cannot measure real voltages,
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
