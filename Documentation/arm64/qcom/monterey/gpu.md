# Quest 1 graphics

The Adreno 540 on the Samsung PVT Quest now changes speed automatically
from **180 to 710 MHz**. Linux runs the clock and voltage controls as soon
as the graphics driver loads. The test image supplies the drawing program.

## Vulkan

The Samsung PVT Quest [rendered a **73 × 53 Vulkan picture**](pvt-sdc-vulkan.txt) on the Adreno
540 under Linux 7.2. Two draws matched all 3,869 pixels, including alpha.
The GPU went to sleep between runs. Changing one term in the fragment
shader made the check fail on 2,915 pixels, exactly as on the host.
Both good pictures also matched the host file byte for byte.

The [drawing test](../../../../tools/testing/overpressure/monterey/vulkan/README.md)
uses one triangle, a six-colour pattern and a copy back to CPU memory.
The headset mode requires Qualcomm device `0x05040001`. QEMU exercises
the same test separately with software rendering.

### Which driver worked

Mesa 26.0.3 stopped at device discovery. Turnip reported that the 540
was unsupported. For the hardware test we loaded the headset's own
Android Vulkan driver directly in a private RAM image. It reported
Adreno 540 and Vulkan 1.1.128. The driver used its Android runtime,
graphics allocator and shader compiler. The image also enabled the
system DMA buffer heap. The final run used the usual Linux firmware
pair listed [below](#build-the-test).

A test adapter in userspace translated the Android driver's KGSL calls
to the Linux MSM render device. It handled a single draw per process
and kept all 21 buffers alive until the GPU finished. It checked both
the completion signal and the GPU fault counter. During development the
GPU reset and the signal still arrived. The fault check caught that.

The cause was a mistake in the adapter's alignment code. Removing the
start of a mapping moved the origin that [the MSM driver](../../../../drivers/gpu/drm/msm/msm_gem.c)
uses to find each page. In one buffer the GPU looked 8 KiB past the
commands. Keeping the full mapping and returning an aligned pointer
inside it fixed the problem. The clean boot recorded zero GPU faults
across the two passing draws and the deliberately incorrect picture.

The hardware experiment used private files and a single-purpose adapter.
It did not exercise the desktop Vulkan loader, a swapchain or SteamVR.
No kernel driver changes were needed.

### Sending the picture to both panels

The CPU scaled the same verified picture into two 1440 × 1600 display
buffers. Copying and scaling took 44.25 ms and 26.08 ms on this run.
The program read back both buffers, enabled both outputs together and
checked that each controller was using the expected buffer. Both counted
**144 refreshes in 2.003 seconds**. Both switched off, the GPU went to
sleep and the headset returned to fastboot with unchanged slot settings.

This measures refreshes of a single still picture. Nobody checked the
lenses during this run. A VR application will need to share buffers
directly or use a faster way to present a fresh pair every 13.9 ms.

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
tests checked the response to a cooling request. The [longer test](#gpu-and-screen-stress-test)
measured heat under load.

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

## GPU and screen stress test

The Samsung PVT Quest held **710 MHz for four minutes** on test34 with
both screens on. All 235 active samples during the timed draw showed
the same speed and no cooling limit. GPU use averaged about 88% in the
driver samples. The [recording](pvt-sdc-gpu-stress.txt) includes all 277
sensor checks from idle through cooldown.

| Reading | Before drawing | Peak during drawing | End of cooldown |
| --- | ---: | ---: | ---: |
| Lower GPU sensor | 31.2 °C | 57.4 °C | 34.7 °C |
| Upper GPU sensor | 31.2 °C | 52.6 °C | 35.1 °C |
| Battery | 28.9 °C | 29.4 °C | 29.4 °C |

The fan averaged 2,084 RPM and stayed at 120 out of 255. The battery
supplied an average of 403 mA with USB connected. This measures only
the battery’s contribution. The GPU stayed below the 75 °C
slowdown point. We also tested [all eight CPU cores alongside the GPU](#combined-cpu-and-gpu-test).

The heavy drawing test delivered **2,880 new picture pairs in 240.070
seconds**, about 12 per second. Both displays refreshed at 72 Hz,
repeating each picture about six times. Both hardware counters advanced
by 15,559 over 216.10 seconds. Linux counted about 60 display events per
second, which would understate the refresh rate. This workload is much
heavier than the moving ball test.

Both color checks passed. There were no GPU faults, display underruns
or speed change warnings. Both screens and the GPU supply switched off.
The hottest chip reading was 36.3 °C at the end of cooldown. We checked
the display counters electronically. We didn’t check the temperature
digits through the lenses. The RAM boot returned to fastboot with the
same boot slots and retry counts.

### Combined CPU and GPU test

On test35 all eight CPU workers covered the [full four-minute draw](pvt-sdc-combined-stress.txt).
The GPU stayed at 710 MHz in all 237 active samples. The four fast CPU
cores slowed down together after about 90 seconds. The smaller cores
held steady. The following averages use the first and last ten complete
seconds of CPU work inside the draw.

| Cores | Start | End | [Short repeat after cooldown](pvt-sdc-combined-retest.txt) |
| --- | ---: | ---: | ---: |
| 0–3 | 1.90 GHz | 1.90 GHz | 1.90 GHz |
| 4–7 | 2.21 GHz | 1.83 GHz | 2.21 GHz |

The fast cores completed about 17% fewer blocks of calculations per
second at the end. Each CPU worker spent at least 238 of the 239
complete seconds running. All arithmetic checks passed.

Linux still requested 2.21 GHz for the fast cores. At 198 seconds the
CPU cooling controls both showed zero and both speed limits remained at
their maximums. The [CPU driver](../../../../drivers/cpufreq/qcom-cpufreq-osm.c)
reads back the requested speed. The cycle counters measure how fast
the cores actually ran. We haven’t established what caused the slowdown.

CPU7 peaked at 70.2 °C, the GPU at 67.6 °C and the battery at 31.1 °C.
The hottest reading fell to 41.8 °C by the end of cooldown. The fan
averaged 2,114 RPM. With USB connected, the battery supplied an average
of 1.07 A during drawing, up from 0.40 A in the graphics-only run.

The renderer completed 2,880 picture pairs in 240.060 seconds. Independent
hardware counts over 212.32 seconds gave 72.000 and 71.995 Hz. Linux
counted 14,400 events per eye. In the short repeat Linux counted 863 and
720 events. We did not independently measure refresh rates in that repeat.
Both screens switched off and the GPU went to sleep. There were no GPU
faults or display underruns. The headset returned to fastboot with the
same boot slots and retry counts.

### Running the test

Use the Samsung PVT GPU image with the verified firmware. Keep USB
connected, the headset off your face and the vents clear. Run
`load-panels`, `check-battery` and `check-cooling` first. On a cool
headset with a steady fan, run the following at the USB prompt.

```sh
set-brightness 96
stress-gpu --short
stress-gpu
```

The [supervisor](../../../../tools/testing/overpressure/monterey/stress-gpu)
samples for five seconds at rest, then starts the renderer. The short
trial draws for 12 seconds and the full run draws for four minutes.
After each run, both screens turn off and sampling continues for
30 seconds. By default the screen test leaves the CPU cores free for
normal work. To load all eight cores too, use the following commands
in place of the two `stress-gpu` commands above.

```sh
stress-gpu --with-cpu --short
stress-gpu --with-cpu
```

The same supervisor watches both workloads and stops them together if
a check fails. Each [CPU worker](../../../../tools/testing/overpressure/monterey/check-speed.c)
runs five seconds longer than the drawing time to cover screen startup.
It checks the arithmetic in every block and records how many cycles
it used each second. The workers and renderer use the same clock so
we can verify that each worker covered the entire draw.

The [renderer](../../../../tools/testing/overpressure/monterey/display/gpu-eyes.c)
draws teal and orange waves across both 1440 × 1600 panels. Each pixel
goes through 72 steps of the wave calculation. Both eyes get a moving
readout of the hotter GPU sensor in degrees Celsius. The program checks
the colors before and after the load. It checks for a fresh temperature
every second and exits if the sample is three seconds old.

The [sensor checks](../../../../tools/testing/overpressure/monterey/stress-common)
are shared with the CPU test. They stop the test at 82 °C on a chip
sensor, 40 °C at the battery, under 3.5 V or under 1,000 RPM. Missing
sensor readings also stop the test. The kernel still controls fan speed
and throttling. The 21 readings include two points on the GPU and the
battery. None reports the temperature of an OLED panel.

### Checking a recording

Save the `GPU`, `SAMPLE`, `FRAME`, `Shader readback passed` and
`Monterey GPU stress passed` lines in order. To avoid gaps in the USB
recording we saved the output in RAM first and compared its SHA-256
after transfer. Run the checker on the host. Add `--short` for a trial.

```sh
tools/testing/overpressure/monterey/check-gpu-stress.py \
    Documentation/arm64/qcom/monterey/pvt-sdc-gpu-stress.txt
```

For a combined run, also save `CPU`, `CPU_TIME`, `DRAW_TIME` and `LOAD`
lines. The final line is `Monterey combined stress passed`. The checker
uses only complete one-second CPU samples inside the draw to calculate
average speeds. It checks that each worker was active for at least
95% of those seconds, just as in the CPU-only test.

```sh
tools/testing/overpressure/monterey/check-gpu-stress.py --with-cpu \
    Documentation/arm64/qcom/monterey/pvt-sdc-combined-stress.txt
```

Optional `DISPLAY` samples record the hardware counters directly.
On this board the two video interfaces start at offsets 0x6a800 and
0x6b000 from the display controller at 0x0c901000. The
[frame count](../../../../drivers/gpu/drm/msm/disp/dpu1/dpu_hw_intf.c)
is at offset 0xac. We read these counters only while both screens were
active. Linux also reports a separate [event count](../../../../drivers/gpu/drm/msm/disp/dpu1/dpu_encoder.c)
that increases each time its vertical blank callback runs. Counting
those callbacks alone can understate how often the panel refreshes.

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
