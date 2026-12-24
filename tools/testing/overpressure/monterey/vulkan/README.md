# Check a Vulkan draw without wearing the headset

This test draws a triangle that covers a 73 × 53 image. The shader paints
an uneven grid with six colours. The CPU waits up to ten seconds for the
GPU, reads the picture back and checks all 3,869 pixels, including alpha.
The odd dimensions help catch errors at row ends and tile edges. The
screens stay off. A pass says nothing about which eye sees which image.

Add `--repeat` to check 24 frames on one device. A black strip changes
width on each draw so a stale image fails the comparison. This reuses the
command pool, image and readback buffer, waiting for each frame before
submitting the next. With `--save-rgba` it saves only the final frame.

## Test the drawing code on a computer

Install the Vulkan headers and loader, Mesa's Vulkan drivers, a C compiler
and `glslangValidator`. From the Linux checkout, run the following commands.
Adjust the Mesa software driver path if your distribution uses another name.

```sh
testdir=tools/testing/overpressure/monterey/vulkan
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json make -C "$testdir" host-selftest
```

Only `--host-selftest` accepts a software renderer. Without it the program
requires Qualcomm's vendor ID and the tested Adreno 540 chip ID
`0x05040001`. It rejects CPU devices.

## Build for the headset

Use the ARM64 [GPU test environment](../../../../../Documentation/arm64/qcom/monterey/gpu.md#build-the-test).
Add the ARM64 packages `libvulkan-dev`, `mesa-vulkan-drivers`, `vulkan-tools`
and their dependencies to the same sysroot. Keep the host and headset
builds in separate directories.

```sh
testdir=tools/testing/overpressure/monterey/vulkan
lib="$GPU_SYSROOT/usr/lib/aarch64-linux-gnu"
out="$KBUILD_OUTPUT/vulkan"
make -C "$testdir" OUT_DIR="$out" CC=aarch64-linux-gnu-gcc \
  CPPFLAGS="--sysroot=$GPU_SYSROOT -B$lib/ -I$GPU_SYSROOT/usr/include/aarch64-linux-gnu -I$GPU_SYSROOT/usr/include" \
  LDFLAGS="-L$lib -Wl,-rpath-link,$lib"
```

Set `GPU_VULKAN` to the absolute path of the binary. Keep both compiled
shaders next to it. QEMU checks that the program rejects the software
driver in headset mode before running the software test.

```sh
export GPU_VULKAN="$out/vulkan-draw-test"
"$testdir/../run.sh" "$KBUILD_OUTPUT" "$busybox"
```

For the headset, set `GPU_FIRMWARE` as in the GPU instructions and build
the RAM image. This option replaces the OpenGL workload with the Vulkan
test and Mesa's hardware driver. It leaves out the software driver.
Unset `GPU_VULKAN` to build the regular GPU test again.

## Check the driver on the headset

Run these commands from a fresh USB test shell.

```sh
load-panels
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.json
vulkaninfo --summary
```

Mesa 26.0.3 rejected the Adreno 540 here. The [hardware result](../../../../../Documentation/arm64/qcom/monterey/gpu.md#vulkan)
used a separate, private test with the headset's own Android driver.
The RAM image built above contains neither that driver nor the adapter
it needs. With a working Vulkan driver, use the following command to
save a frame. Pick a fresh path for each run. The program only writes
the 15,476 bytes of RGBA data after every pixel passes.

```sh
cd /usr/share/monterey
vk-draw --save-rgba /tmp/frame.rgba fullscreen.vert.spv pattern.frag.spv
```

## Show a verified frame

Only after a successful draw, keep the headset off your head and run
the following in the same RAM session. Both panels must start idle.

```sh
set-brightness 96 && vk-show /tmp/frame.rgba
cat /sys/class/drm/card0-DSI-*/enabled
```

The presenter checks the file size and alpha, scales and dims the image,
then reads back each display buffer before switching on both panels.
It checks both refresh counts over two seconds and turns the panels off.
Both outputs should report `disabled`. The counters measure how often
the displays refresh the same picture.
