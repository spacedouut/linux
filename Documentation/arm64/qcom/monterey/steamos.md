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
The PVT B reader keeps the display, GPU and cameras out of the test.
A running SteamVR server alone cannot show that the compositor drew a
frame or that head tracking worked.

## Emulation

QEMU booted the headset's systemd 258.2-2-arch and its libraries from a
small, disposable ext4 partition under Linux 7.2. The diagnostic checked
PID 1, the overlay and disk protection. The disk checksum stayed the same.
A separate run stalled the service deliberately and the timer restarted
the virtual machine.
