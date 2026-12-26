# Oculus Quest 1 · Samsung PVT and PVT B

This is an ARM64 host build and an initramfs smoke test. The device trees leave
UFS and display takeover disabled. Do not boot these outputs on a headset.
An inherited display can remain lit at an unsafe brightness. There is no
thermal or panel safety validation in this test.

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
