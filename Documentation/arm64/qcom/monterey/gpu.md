# Quest 1 graphics

Linux found the Adreno 540 on the Samsung PVT headset. **Hardware drawing
still needs a test.** The CPU ran the first Mesa test in software. The
two screens stayed off.

## What worked

On three RAM boots with test26 and two versions of test27, the GPU, its
clock controller and its memory controller all attached to their drivers. Linux created
`/dev/dri/card0` and `/dev/dri/renderD128`. The graphics power domains
were off. All three runs returned to fastboot with the same boot slots.

The [GPU board](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-gpu.dts)
only allows 257 MHz, the lowest speed in the Linux table. The graphics
supply on PM8005 S1 reported 716 mV. Neither reading tells us how the
chip behaves under load. Test27 fixed a cooling registration error from
test26. Linux now lists `devfreq-5000000.gpu` with one state. It can't
slow the GPU further. Check voltage control before adding speeds.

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
reported placeholder supplies for `vdd` and `vddcx`. Check the real power
domains and PM8005 S1 under load on the first hardware run.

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
| `a530_pm4.fw`, `a530_pfp.fw` | `/vendor/firmware` on the 4.4 Quest. Its A540 uses these two A530 files. |
| `a540_gpmu.fw2` | `/vendor/firmware` on the same Quest |
| `a540_zap.mdt`, `a540_zap.b00`, `a540_zap.b01`, `a540_zap.b02` | `/firmware/image` on the same Quest |

Test28 uses the seven files from one 4.4 installation. We compared
their SHA-256 sums after copying them and checked the files inside the
RAM image. Both A530 files differ from the Ubuntu 26.04 copies. The
MDT contains the first two parts. The third holds the 4,916-byte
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

For a visible test run `set-brightness 96` followed by
`MESA_SHADER_CACHE_DISABLE=true gpu-eyes --show`. Look for a moving teal
ball in the left eye and an orange one in the right. The program switches
both screens off after eight seconds. It reports each screen's refresh
count and the rate of completed picture swaps for both eyes together.
A screen can refresh many times while repeating the same picture.
