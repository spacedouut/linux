# Check a Vulkan draw without wearing the headset

This test draws a triangle that covers a 73 × 53 image. The shader paints
an uneven grid with six colours. The CPU waits up to ten seconds for the
GPU, reads the picture back and checks all 3,869 pixels, including alpha.
The odd dimensions help catch errors at row ends and tile edges. The
screens stay off. A pass says nothing about which eye sees which image.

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
Add the ARM64 Vulkan development files to the same sysroot. Keep the
host and headset builds in separate directories.

```sh
lib="$GPU_SYSROOT/usr/lib/aarch64-linux-gnu"
out="$KBUILD_OUTPUT/vulkan"
make -C "$testdir" OUT_DIR="$out" CC=aarch64-linux-gnu-gcc \
  CPPFLAGS="--sysroot=$GPU_SYSROOT -B$lib/ -I$GPU_SYSROOT/usr/include/aarch64-linux-gnu -I$GPU_SYSROOT/usr/include" \
  LDFLAGS="-L$lib -Wl,-rpath-link,$lib"
```

Run the program with both compiled shaders on the target.

```sh
./vulkan-draw-test fullscreen.vert.spv pattern.frag.spv
```

The test uses only Vulkan 1.0 features. It needs a working driver for
the selected GPU. An error while listing devices means the draw has
not started.
