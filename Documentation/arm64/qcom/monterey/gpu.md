# Quest 1 graphics

The Adreno 540 on the Samsung PVT Quest now changes speed automatically
from **180 to 710 MHz**. Linux runs the clock and voltage controls as soon
as the graphics driver loads. The test image supplies the drawing program.

## Automatic speed and cooling

On the [test33 RAM boot](pvt-sdc-gpu-speed.txt), occasional drawing ran at
180 MHz. Five seconds of continuous drawing took the GPU to 710 MHz.
The clock dropped back to 180 MHz when the work eased. The color checks
passed before and after the load, then the GPU went to sleep.

In a separate run we changed the speed limit one step at a time while
the GPU was busy. The graphics clock matched all eight requests.
The voltage readings below came from the regulator driver on this headset.
They can vary with the chip and conditions.

| GPU clock (MHz, rounded) | Supply (mV) |
| ---: | ---: |
| 180 | 608 |
| 257 | 612 |
| 342 | 624 |
| 414 | 680 |
| 515 | 764 |
| 596 | 828 |
| 670 | 876 |
| 710 | 908 |

Either GPU sensor can ask Linux to slow down at 75 °C. We tested them
one at a time by temporarily lowering the threshold to 25 °C while the
headset was cool. Test32 exposed a rounding error when the GPU asked for
a boost during cooling. Linux converted 596,000,097 Hz to 596,001 kHz,
then rounded up again to 670 MHz. Test33 [rounds down at the upper
limit](../../../../drivers/devfreq/devfreq.c). All 15 samples per sensor
stayed within the requested limits of 670 or 596 MHz. We restored both
thresholds to 75 °C and verified the 710 MHz maximum returned. These short
tests leave sustained performance at high temperatures unmeasured.

With both panels on, test33 completed **575 paired swaps in 8.014 seconds**
at 1440 × 1600 per eye. Each display refreshed 577 times. The GPU clock
read 180 MHz during one sample. Both panels and the graphics supply
switched off afterward. Linux counted 80 speed changes across all the
tests on that boot, with no GPU faults, display underruns or clock
transition warnings. The moving ball is a light workload for this GPU.

### How Linux picks the voltage

The [graphics voltage driver](../../../../drivers/pmdomain/qcom/cpr3-gfx.c)
uses calibration stored in the chip. It adjusts the supply as the GPU
runs and changes the memory setting when crossing 414 MHz. The board
keeps the 4.4 limit of 1,052 mV. The GPU power switch still controls
when that supply turns on and off.

The driver and [clock table](../../../../arch/arm64/boot/dts/qcom/msm8998-gfx-cpr.dtsi)
come from the [Qualcomm series used for CPU speed control](https://lore.kernel.org/all/20261219-cpr3-gfx-v16-0-34de6f321794@oss.qualcomm.com/).
Only the experimental Samsung PVT GPU board includes the table.
The [build check](../../../../tools/testing/overpressure/monterey/check-board.py)
compares every graphics clock and both power levels with the 4.4 clock
controller table. That table includes 180 MHz. The old graphics driver
used 257 MHz as its lowest active speed.

We first tested 180 through 342 MHz in test31. The first drawing check
failed in QEMU and on the Quest because the test released a buffer too
early. We corrected the program and copied it into RAM for the retest.
Test32 and test33 include the corrected program. All three boots returned
to fastboot with the same boot slots.

## First hardware rendering at 257 MHz

Test28 loaded the firmware, then crashed in `a7xx_reset_memstore()` when
Mesa created a queue. The shared driver tried to clear a timestamp in
memory only newer chips allocate. Test29 left that operation to the
drivers that own the memory.

With all seven files from the Quest, both offscreen test29 runs passed
the pixel checks but each logged two GPU faults at address zero. The
4.4 command firmware lacks the marker that the Linux A5xx driver uses
to enable `WHERE_AM_I` and preemption. On the same kernel, replacing the
two A530 files together with Ubuntu's copies cleared the faults. This
comparison doesn't tell us which individual change was responsible.

In test29-ubuntu, Mesa 26.0.3 reported `FD540`, OpenGL ES 3.1 and chip
ID `0x05040001`. All four offscreen runs returned teal (17, 177, 172)
and orange (215, 95, 26), with a one-second pause between draws.
The GPU returned to sleep after each run.

With both screens on, Linux completed 573 paired swaps in 8.000 seconds.
The two display counters advanced by 576 and 577. The graphics supply
was on at 716 mV. Both screens and both GPU power domains turned off
afterward. There were no GPU memory faults or display underruns.
The driver also reported two warnings while tracking speed changes.
The clock ran at 257,000,024 Hz. Linux expected exactly 257,000,000 Hz
when looking up the previous speed on wake. Test30 uses the measured
rate for this board. It ran at the same clock and voltage with no
frequency warnings.

The [test30 console log](pvt-sdc-gpu.txt) shows 573 paired swaps in
8.014 seconds and 577 refreshes per screen. We also sampled the GPU's
power state during the pause between two offscreen draws. It was
suspended, woke to draw the second color correctly, then suspended
again. No GPU faults or display underruns appeared. Both screens
switched off.

On a second test30 boot, the viewer confirmed smooth motion, with a
teal ball in the left eye and an orange ball in the right. Linux
completed 574 paired swaps in 8.014 seconds. Each screen refreshed
577 times. Both screens switched off and the GPU went back to sleep.
All five firmware test boots returned to fastboot with the same slots.

## First tests without firmware

On three RAM boots with test26 and two versions of test27, the GPU, its
clock controller and its memory controller all attached to their drivers.
Linux created `/dev/dri/card0` and `/dev/dri/renderD128`. The graphics
power domains were off. All three runs returned to fastboot with the same boot slots.

In test27 the [GPU board](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-gpu.dts)
only allowed 257 MHz, the lowest speed in the Linux table. The graphics
supply on PM8005 S1 reported 716 mV. Test27 fixed a cooling registration error from
test26. Linux listed `devfreq-5000000.gpu` with one state. That version
couldn’t slow the GPU further.

In test27, Mesa 26.0.3 used its software renderer, softpipe. It drew a
teal ball, waited one second, then drew an orange ball at a different
position. The two samples were RGB (17, 177, 173) and (216, 95, 26),
matching the ARM64 QEMU run. The old position went dark. The original
test27 image let Mesa look for a GPU during this check. That triggered
a request for the missing `a530_pm4.fw`. Both GPU power domains stayed
off.

On the third boot, test27-guard, we ran the software check first. The
same samples passed. After loading the drivers, the program refused
both a second software run and a hardware run without firmware. This
time the kernel logged no failed firmware request. The driver still
reported placeholder supplies for `vdd` and `vddcx`. The board uses
PM8005 S1 through the GPU power domain.

## Build the test

Use the [USB test tools](README.md) and an ARM64 Ubuntu sysroot.
We unpacked the Ubuntu 26.04 arm64 packages for `libc6-dev`, `libdrm-dev`,
`libgbm-dev`, `libegl-dev`, `libgles-dev`, `libegl-mesa0`, `libgl1-mesa-dri`
and their dependencies into one directory with `lib` pointing to `usr/lib`.
Set `GPU_SYSROOT` to its absolute path. Set `busybox` to the static ARM64
BusyBox executable.

For hardware rendering set `GPU_FIRMWARE` to a private directory containing
the uncompressed files below. Keep the files and images that include them
out of Git. Without that directory, leave the variable unset to build a
software test. The QEMU test always leaves out firmware.

| File | Where to get it |
|---|---|
| `a530_pm4.fw`, `a530_pfp.fw` | The matching pair from Linux firmware. We decompressed the two `.zst` files from Ubuntu 26.04’s `linux-firmware-qualcomm-graphics` package. |
| `a540_gpmu.fw2` | `/vendor/firmware` on the 4.4 Quest |
| `a540_zap.mdt`, `a540_zap.b00`, `a540_zap.b01`, `a540_zap.b02` | `/firmware/image` on the same Quest |

We checked SHA-256 sums after copying the Quest files, then compared
the files in the RAM image with their sources. The build checks for
the Linux PFP marker and rejects the version from the reference Quest.
The MDT contains the first two parts. The third holds the 4,916-byte
program. The build checks the parts fit together and fit in memory.

The 4.4 log places the signed image at 0xfcc00000 and reserves 8 KiB.
Linux uses the same range and asks the headset to authenticate it. The
[Adreno driver](../../../../drivers/gpu/drm/msm/adreno/a5xx_gpu.c)
also needs to ask the headset to restart that code when the GPU wakes.

Run these commands from the kernel root with a fresh output directory.

```sh
umask 077
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/gpu-test"
testdir=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -h -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config \
    "$testdir/panels.config" > "$KBUILD_OUTPUT/fragment"
cat "$testdir/gpu.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules
make CHECK_DTBS=y qcom/msm8998-oculus-monterey-pvt-sdc-gpu.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-gpu "$KBUILD_OUTPUT/monterey-gpu.img"
```

## Test from the USB prompt

On a fresh software test boot run `GALLIUM_DRIVER=softpipe gpu-eyes --simulate`
before loading the display drivers. With firmware missing, `load-panels`
can check driver attachment but stops before opening the graphics device.

On a fresh boot with firmware, run `load-panels`, then
`MESA_SHADER_CACHE_DISABLE=true gpu-eyes`. Check for chip ID
`0x05040001`, a Mesa renderer naming the 540, and `Shader readback passed`.
Check the kernel log for errors after the pause. Software rendering cannot
pass this hardware test.

For a speed test, keep the screens off and run the following from the
USB shell. The test checks the colors, draws occasionally for 1.5 seconds,
draws continuously for five seconds, then slows down and checks the colors
again. The kernel chooses the clock and voltage throughout.

```sh
cd /sys/class/devfreq/*gpu*
cat governor available_frequencies
MESA_SHADER_CACHE_DISABLE=true gpu-eyes --load &
pid=$!
while kill -0 "$pid" 2>/dev/null; do
    cat cur_freq
    sleep 0.25
done
wait "$pid"
sleep 1
cat device/power/runtime_status trans_stat
```

Check for `suspended` after the test. While asleep, the clock can show
a parked rate of 27 MHz or a saved target even though the power is off.

For a visible test run `set-brightness 96` followed by
`MESA_SHADER_CACHE_DISABLE=true gpu-eyes --show`. Look for a moving teal
ball in the left eye and an orange one in the right. The program switches
both screens off after eight seconds. It reports each screen's refresh
count and the rate of completed picture swaps for both eyes together.
A screen can refresh many times while repeating the same picture.
