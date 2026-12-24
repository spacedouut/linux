# Booting the installed SteamOS in a test session

The Samsung PVT B board uses ID `<8 0xc>`. Its standard test tree keeps
storage disabled. The separate PVT B reader enables the same UFS controller
as the Samsung PVT reader and retains the PVT B board ID. The two trees
cannot be swapped.

## Build the kernel

Use the [ARM64 build environment](README.md) and a fresh output directory.
These commands build a kernel and device tree only.

```sh
t=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -hv '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config \
    "$t/reader.config" > "$KBUILD_OUTPUT/fragment"
cat "$t/steamos.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
board=msm8998-oculus-monterey-pvt-b-sdc-reader.dtb
make -j4 Image.gz modules "qcom/$board"
"$t/check-board.py" --reader "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$board"
```

## Build with the Samsung panels and head motion

For the PVT B VR test, use a separate output directory. This board
enables storage, both panels and SyncBoss. It leaves the cameras, audio
DSP, charging controls and GPU disabled. The GPU fragment supplies the
clock and regulator options from the tested kernel configuration.

```sh
t=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -hv '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config \
    "$t/reader.config" "$t/steamos.config" "$t/panels.config" \
    "$t/gpu.config" "$t/sensors.config" | awk '!seen[$0]++' > "$KBUILD_OUTPUT/fragment"
cat "$t/pvt-b-vr.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
board=msm8998-oculus-monterey-pvt-b-sdc-vr.dtb
make -j4 Image.gz modules "qcom/$board"
"$t/check-board.py" --pvt-b-vr "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$board"
```

To use the Adreno 540, build the GPU variant as well. It shares the GPU
power and cooling settings with the Samsung PVT board. Supply the
[GPU firmware](gpu.md#build-the-test) before opening the render device.

```sh
board=msm8998-oculus-monterey-pvt-b-sdc-vr-gpu.dtb
make "qcom/$board"
"$t/check-board.py" --pvt-b-vr --gpu "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$board"
```

This builds the kernel and modules. The RAM launcher and the OpenVR
driver used below are separate userspace test programs.

## Test the tracking processor separately

For a FastRPC test, start with the PVT B VR fragment above. This variant
adds the audio DSP and its memory controller to the GPU board. It leaves
the cameras and audio codecs off. The usual VR boards are unchanged.

```sh
cat "$t/fastrpc.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
board=msm8998-oculus-monterey-pvt-b-sdc-vr-dsp.dtb
make -j4 Image.gz modules "qcom/$board"
"$t/check-board.py" --pvt-b-vr --gpu --fastrpc "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$board"
```

Include the headset’s matching `adsp.mdt` and its numbered firmware
segments in `/lib/firmware/qcom/monterey/` in the initramfs. When loading
`arm_smmu`, allow `5100000.iommu` to bind alongside the display and GPU
memory controllers. Check that the ADSP reports `running` and that
`/dev/fastrpc-adsp-secure` appears. These checks confirm that Linux can
reach the DSP. Starting a tracking session also needs a userspace listener
and the headset’s tracking libraries and calibration.

## What the test boots

[Nicolas Riera's init script](https://github.com/nicolas-riera/Quest1-SteamOS/blob/56affaac41bd994e49b6fcfe2ac7040d9fc2b5c0/initrd/init)
supports several storage layouts. The reference headset has a full install
with the SteamOS root directly on the ext4 `userdata` partition. The
temporary test initramfs supports only that layout. Its checks and USB
console are separate from the installer's partition reader.

The device tree alone allows writes. The test initramfs marks each disk
read-only and checks the partition before mounting it with `ro,noload` to
skip journal replay. Use a cleanly shut down system. The writable layer
of the overlay lives in RAM. The test leaves the installed boot images,
slot selection and SteamOS root selection alone.

The initramfs starts the installed systemd as PID 1 with only a diagnostic
service. An independent timer requests fastboot if startup stalls. The
SteamVR check runs the installed launcher as the SteamOS user with a
temporary home directory and the existing OpenVR paths. It skips the
normal desktop, Steam client and Android hardware services.

The [4.4 display path](https://github.com/nicolas-riera/Quest1-SteamOS/blob/56affaac41bd994e49b6fcfe2ac7040d9fc2b5c0/docs/direct-scanout.md)
uses Qualcomm framebuffer commands. Our native display path uses DRM/KMS.
The storage-only PVT B reader leaves display control to the bootloader.
A running SteamVR server alone cannot show that the compositor drew a
frame or that head tracking worked.

## Emulation

QEMU booted the headset's systemd 258.2-2-arch and its libraries from a
small, disposable ext4 partition under Linux 7.2. The diagnostic checked
PID 1, the overlay and disk protection. The disk checksum stayed the same.
A separate run stalled the service deliberately and the timer restarted
the virtual machine.

## Samsung PVT B result

The first RAM image stalled at the logo and left no saved crash log.
A storage-disabled 7.2 image then reached the USB console. The revised
initramfs arms its return timer immediately, waits for the USB controller
and starts the console before mounting the SteamOS partition.

Two temporary boots ran the installed systemd 258.2-2-arch as PID 1 on
Linux 7.2. The diagnostic checked that the disks stayed read-only and
that the root filesystem was an overlay. Both runs returned to fastboot.
They used a single diagnostic service, so the normal desktop and Steam
session remain untested.

On the first run the temporary home hid the Steam client library. The
second exposed the installed library directories with read-only bind
mounts. The virtual X server started. Linux reported an undefined
instruction in `steamclient.so` while running `vrserver`. The instruction
was `SWPA`, an Arm Large System Extensions (LSE) atomic swap. The
[Quest 1 processor lacks LSE](https://github.com/nicolas-riera/Quest1-SteamOS/blob/56affaac41bd994e49b6fcfe2ac7040d9fc2b5c0/docs/steamvr-port.md#L78-L87).
[Nicolas's 4.4 kernel emulates these operations](https://github.com/nicolas-riera/Quest1-SteamOS/blob/56affaac41bd994e49b6fcfe2ac7040d9fc2b5c0/kernel/lse_emul.c).
The initial 7.2 build did not.

Monado opened its socket but selected a simulated headset and then
faulted. This reader image has neither the Android graphics services nor
a live graphics or tracking device. No SteamVR frame reached the panels.

## SteamVR on the Snapdragon 835

The SteamOS test config enables `CONFIG_ARM64_LSE_EMULATION`. On an older
CPU, Linux handles 64-bit applications' LSE atomic instructions and the
Armv8.3 LDAPR load when they trap. It leaves the CPU features reported to
applications alone. The system-wide count of completed emulations is in
`/sys/module/lse_emul/parameters/count`.

With emulation enabled, the installed `vrserver` ran until the eight-second
test timeout. The counter rose from 0 to 11,197 during the test. Linux
reported no undefined instruction. The disks stayed read-only and the
headset returned to fastboot with the same slot state.

Monado still selected a simulated headset and crashed. Its log also
reported a missing `libvulkan.so`. The diagnostic did not establish the
cause of the crash or start a working compositor.

[Nicolas's instruction survey](https://github.com/nicolas-riera/Quest1-SteamOS/blob/e8937b0484f917b52a79485dfa0161949b04cd68/docs/steamvr-port.md#L79-L99)
and his kernel cover LSE and LDAPR. His 4.4 system also backports system
calls such as `statx` and `pidfd_open` that 7.2 already has. His
[Vulkan compatibility layer](https://github.com/nicolas-riera/Quest1-SteamOS/blob/e8937b0484f917b52a79485dfa0161949b04cd68/docs/steamvr-port.md#L363-L374)
handles graphics features such as timeline semaphores in userspace.
It also gives the compositor a
[virtual direct-mode display](https://github.com/nicolas-riera/Quest1-SteamOS/blob/e8937b0484f917b52a79485dfa0161949b04cd68/src/vklayer-steamvr/quest1_display.c#L1-L9)
and passes the finished images to the headset driver. These parts depend
on the graphics stack. FEX translates x86 games separately. The ARM64
SteamVR server ran without FEX in this test.

## Starting the installed SteamVR session

Running `vrcmd --waitforquit` after `vrserver --keepalive` requested a
headset and started the compositor. This exposed another dependency.
The installed Monado build calls Android's hardware buffer allocator.
With a Linux Vulkan driver it found the renderer, then aborted while
loading `libnativewindow.so`. SteamVR reported no headset.

A separate RAM test used an OpenVR driver with a fixed pose, Mesa's
Lavapipe software renderer and the Quest 1 Vulkan display layer adapted
for Linux. The compositor needed the installed port's
`enableLinuxVulkanAsync` setting. With that option disabled it stopped
because it had no compute queue.

On Linux 7.2 the installed ARM64 SteamVR 2.19.3 server, compositor and
dashboard ran together. An OpenVR client connected, submitted an overlay
and read advancing frame numbers from the compositor. The test used a
temporary home directory and a read-only system disk. It did not sign
in to Steam or use the Adreno GPU.

## Dashboard on the native panels

Two short RAM boots of the same PVT B image started the installed ARM64
SteamVR 2.19.3 dashboard. A Linux OpenVR driver took orientation from
the SyncBoss IIO device. It reported 998 gravity samples before switching
to live orientation on each boot. This checks rotation only. Nobody wore
the headset or verified tracking accuracy through the lenses.

The launcher skipped Android hardware services, the Android memory
allocator and the installed Monado driver. It used a temporary home,
the Linux Vulkan loader and Mesa Lavapipe. The adapted Vulkan layer
still supplied the display interface and shared timeline semaphores.
The kernel handled LSE and LDAPR traps, cooling and the physical panels.

The test client asked SteamVR to open the dashboard without drawing an
overlay of its own. The presenter copied completed stereo frames into
DRM buffers and checked sampled pixels in both buffers. OpenVR kept
reporting a visible dashboard and advancing frame numbers. Both runs
switched the panels off and returned to fastboot with unchanged slot state.

| Run | Distinct stereo updates | Verified pixels | Left and right refreshes | Time |
| --- | ---: | ---: | ---: | ---: |
| First | 24 | 44,640 | 756 and 757 | 10.504 s |
| Repeat | 23 | 42,780 | 756 and 757 | 10.500 s |

One dashboard texture timed out on the first run and succeeded on retry.
The repeat logged no overlay texture errors. The screens refreshed at
72 Hz while software rendering produced about two new stereo pictures per
second at 576 × 320 total. This is a startup check. It does not establish
playable performance, positional tracking, controller input or sign-in.

## Dashboard on the Adreno 540

Two RAM boots of the same PVT B GPU image ran the installed SteamVR
2.19.3 dashboard with Qualcomm Vulkan. The SteamOS user ran the compositor
and the dashboard with the installed libhybris and a temporary adapter.
The adapter translated the Android GPU calls to the standard MSM render
node and shared buffers through DMA-BUF. No KGSL kernel driver was loaded.

The compositor waited indefinitely for a timestamp until the adapter
exposed the fixed A540 always-on counter requested by the Vulkan driver.
This is KGSL group 27, counter 0, the same register pair that Linux reads
for `MSM_PARAM_TIMESTAMP`. The test checked MSM completion fences and the
GPU fault counter. The MSM busy meter showed GPU activity on both runs.

The headset was tilted nearly vertical. The test driver used its starting
orientation as straight ahead and continued to apply live SyncBoss
rotation. The checker required changing content in each half of the
compositor image late in the run. This caught an earlier run in which
OpenVR reported a visible dashboard but the right half was black.

| Run | Distinct stereo updates | Verified pixels | Left and right refreshes | Time |
| --- | ---: | ---: | ---: | ---: |
| First | 273 | 507,780 | 756 and 756 | 10.506 s |
| Repeat | 262 | 487,320 | 756 and 756 | 10.502 s |

The presenter sampled about 25 to 26 new pictures per second at 576 × 320
total. It copied them through CPU memory to the two DRM buffers, dimmed
and scaled them, and checked pixels there. The panels refreshed at 72 Hz.
These measurements cover the dashboard with no one wearing the headset.
They do not measure game performance or verify the optics.

The disks stayed read-only. Both runs turned off the displays and returned
to fastboot with the same slot state. The private image used a test kernel
that omitted the ARM64 vDSO getrandom entry so the installed Bionic
compatibility library could use its thread-local storage slot. The normal
getrandom system call remained available. The kernel build above does not
include that local change or the userspace adapter.

## Full-resolution SteamVR environment

The same Quest ran SteamVR 2.19.3 with its compositor environment and
live SyncBoss rotation. The runtime reported 1500 × 1664 per eye at
100% render scale. It applied the headset driver's lens correction and
produced 1440 × 1600 per panel. The test kept the dashboard closed.

The compatibility layer used one linear Vulkan image per eye and shared
the backing memory with the DRM display driver through DMA-BUF. The
presenter switched both panels in one atomic commit and released the
previous pair after the switch. This removed the CPU copy and scaling.
The layer combined compatible render passes and used one sample per pixel.

Waiting for the GPU while holding the display event lock delayed the next
frame even when rendering took less than 14 ms. Queueing the display
event fence on the submission worker let SteamVR wake on time. The
presenter still waited for rendering to finish before showing each pair.

Two RAM boots each delivered 612 stereo updates in 8.50 seconds after
warmup. Both display controllers counted 612 refreshes in each interval.
The test ran off-head with the installed disks read-only. It checked
rotation, frame delivery and display shutdown. It did not test positional
tracking, games, SteamVR Home or how the image looked through the lenses.

### Dashboard with live rotation

The dashboard also reached the stock rate once the userspace adapter
could submit work while earlier jobs were running. A worker checked
each DRM fence and the GPU fault count before advancing the completion
timestamp. The test requested the highest stock CPU and GPU frequencies
and kept thermal protection enabled.

| RAM boot | Stereo frames | Refreshes per eye | Seconds | Frames per second |
| --- | ---: | ---: | ---: | ---: |
| First | 612 | 612 | 8.500105 | 71.999 |
| Repeat | 612 | 612 | 8.500041 | 72.000 |
| Longer run | 1,583 | 1,585 | 22.013844 | 71.909 |

The first two boots used the same image. The longer test removed a
6,000-job limit in the adapter and reached 8,397 submissions. No GPU
faults were reported. The presenter sampled 960 pixels per eye after
each commit. The samples changed in each eye on every measured frame.
OpenVR reported a changed pose on all 61 comparisons during the longer
run. Small changes are expected from a stationary sensor.

All three sessions turned both displays off and returned to fastboot
with the boot slot unchanged. These are short, warmed-up measurements
of the SteamVR dashboard without a signed-in Steam session. The adapter
and launcher remain local to the RAM test.
