# Monterey PVT B staged UFS probe

The installed SteamOS configuration builds the Qualcomm host into the kernel.
A PVT B boot with a built-in host stopped before the USB console appeared.
This separate RAM test delays host discovery until the console is available.
The diagnostic configuration also changes DMA and IOMMU options, so the
successful run leaves the original failure unexplained.

Use the build environment and reference DTB from [README.md](README.md).
Run from the kernel root.

```bash
set -eo pipefail
cfg=arch/arm64/configs
sed '/^# CONFIG_SCSI is not set$/d' "$cfg/monterey.config" |
    cat - "$cfg/monterey-ufs-probe.config" > "$KBUILD_OUTPUT/ufs-probe.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/ufs-probe.inputs" alldefconfig
grep -x CONFIG_SCSI_UFS_QCOM=m "$KBUILD_OUTPUT/.config"
target=msm8998-oculus-monterey-pvt-b-sdc-ufs
make -j4 Image.gz "qcom/$target.dtb"
make -j4 modules
test -s "$KBUILD_OUTPUT/drivers/ufs/host/ufs-qcom.ko"
tools/testing/overpressure/monterey/check-board.py --ufs \
    "$KBUILD_OUTPUT/vs1-pvt-b-sdc.dtb" \
    "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$target.dtb"
```

Package only that DTB with the matching Image.gz, the matching ufs-qcom.ko
and a private RAM initramfs without module autoload, automount or installed
startup scripts. The default RAM target has the same bootloader IDs.
Check panel reset ownership on the packed DTB and GPIO8 and GPIO9 low at
runtime. Require a working USB console and no SCSI disks before loading
the module. Loading it exposes real writable storage.

For enumeration, load the module once, wait for GPT discovery and set the
disks and partitions read-only. Verify every flag and exactly one userdata
partition by PARTNAME. Keep volumes unmounted. Check the kernel log for
link, I/O and translation faults, then return to the bootloader.

The Samsung PVT B test found 63 disk and partition nodes twice. A separate
authorized ext4 test wrote a temporary text file, synced, unmounted,
flushed block buffers and compared the bytes after remount. The first
writable mount also replayed the journal. After cleanup a read-only mount
confirmed removal. This tests a single file on that unit. Sustained I/O,
suspend and booting the installed OS remain open.
