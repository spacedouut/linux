# Quest 1 tracking cameras on PVT B SDC

The optional camera DTB connects the four SyncBoss camera power devices to
the MSM8998 camera subsystem. The default board does not probe the array.
Use this only where firmware grants access to BLSP12. See [SyncBoss](syncboss.md)
for the SPI transport, calibration and userspace device nodes.

## Build and check

Use an ARM64 cross compiler, libfdt and a separate, absolute KBUILD_OUTPUT
directory. QUP SPI needs PM_OPP, selected by PM_DEVFREQ. Confirm it in the
generated configuration before testing. Without it the SPI controller can
fail at devm_pm_opp_set_clkname with error -95.

```bash
mkdir -p "$KBUILD_OUTPUT"
cat arch/arm64/configs/monterey{,-syncboss,-cameras}.config > "$KBUILD_OUTPUT/camera.inputs"
make O="$KBUILD_OUTPUT" KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/camera.inputs" alldefconfig
grep -x CONFIG_PM_OPP=y "$KBUILD_OUTPUT/.config"
dt=msm8998-oculus-monterey-pvt-b-sdc-cameras.dtb
make O="$KBUILD_OUTPUT" -j4 Image.gz "qcom/$dt"
python3 tools/testing/overpressure/monterey/check-cameras.py \
    "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$dt"
```

The host test checks the board ID, supplies, MCLK selections, graph, lane
numbers and VFE stream IDs. It cannot verify electrical timing or capture.

## Capture interface

SyncBoss still owns group power, configuration and synchronized start.
CAMSS exposes the receiver queues via the media controller and V4L2.
Each subdevice describes the 8-bit mode. Configure the MCU to match.
The capture path uses V4L2 buffers and does not require msm_camera or ION.

| Camera | CSIPHY source pad | CSID | ISPIF | VFE | RDI |
| --- | --- | --- | --- | --- | --- |
| 0 | 0 pad 1 | 0 | 0 | 0 | 0 |
| 1 | 1 pad 1 | 1 | 1 | 0 | 1 |
| 2 | 2 pad 1 | 2 | 2 | 1 | 0 |
| 3 | 2 pad 3 | 3 | 3 | 1 | 1 |

On a verified headless test system, hold both panel reset lines low and
leave storage disabled. Do not start capture automatically at probe.

1. Set the SPI transaction length to 248 bytes and period to 1000 us before
   opening the command device. Read control replies by sequence and type.
   Send 40, expect 70 with mask 0x0f. Command 51 reads each sensor ID at
   0x300a/b, expected 0x7750. For discovery only, finish with 41.
2. Choose eight bits with 3/140, initialize 46 with count four, wait 120 ms
   and verify 640 by 480 at 0x3808 through 0x380b. Set 3/137 to 33333 us
   as a little-endian 32-bit period.
3. Configure the links above and Y8_1X8 at 640 by 481. Request GREY on
   VIDEO_CAPTURE_MPLANE, one plane with 640-byte stride and at least
   307840 bytes. The first row carries metadata. Queue four buffers per
   node and arm all four video nodes before starting the MCU.
4. Set 3/141 tag mode 1, start 44 with count four and send tagged exposure.
   Read frames only with explicit permission. Stop 45, confirm streaming
   is off at 0x0100, release V4L2 queues, deinitialize 47 and release 41.
   Check the four MCLK enable counts and camera regulator requests return
   to zero. Verify no SMMU faults or receiver stop timeouts.

## Sources and limits

Meta 6929f734ce0e602018790ff3a52dc7bad646af60 supplies board wiring in
arch/arm64/boot/dts/oculus/vs1{,-camera}.dtsi and clock and power order
in drivers/staging/oculus/mcu/syncboss/syncboss_camera.c. See also
arch/arm64/boot/dts/qcom/msm8998{,-v2}-camera.dtsi and the camera_v2
sensor/csiphy/include/msm_csiphy_5_0_1_hwreg.h and ispif/msm_ispif.c.
Nicolas' Quest1-SteamOS bc10346afe363385cd3daf7be8109496c3ac1858 uses
src/qcam/qcam.c for the group sequence. Its kernel/camera-csiphy-release.patch
describes the need to release both users of PHY2 when a client exits.

One PVT B headless RAM test returned all four chip IDs and four first
frames. The original frame-boundary teardown timed out after MCU stop.
A subsequent arm-only run with immediate ISPIF stop and idle polling
released all queues without timeouts. Verify that change after a live
stream before relying on it. Sustained frame rate, long-running DMA,
client death, simultaneous IMU, other variants and display coexistence
remain untested. Reported clock rates are Linux clock framework readings.

## Supervised restart test on Quest A

Build the separate test executable with the same Linux userspace headers
used for other ARM64 probes. No additional library or image change is needed.

```bash
aarch64-linux-gnu-gcc -std=gnu11 -O2 -Wall -Wextra -Werror -static \
    tools/testing/overpressure/monterey/camera-cycles.c -o "$KBUILD_OUTPUT/camera-cycles"
```

Only after explicit capture permission, verify the physical unit, dark
panels held in reset, storage disabled, BLSP12 access, recovery path,
matching calibration and a fresh headless camera DTB as above. Use a
private, isolated RAM session with no other camera or SyncBoss clients.
Mount sysfs and debugfs and verify that CAMSS is /dev/media0. The program
needs access to the device nodes, SPI settings, debugfs and /dev/kmsg.
The DT checks cannot identify a physical unit or measure reset levels.

The only active invocation is `camera-cycles --quest-a-headless-metadata-only`.
Never autorun it. It arms four queues with four buffers each before
starting the group. It requests a read-only mapping of the first 90 bytes
of each buffer. The MMU maps a page, and DMA still writes full frames.
The test accesses selected metadata bytes only. Keep output private.

Three cycles alternate receiver order and open and close the entire
group each time. Cycle one releases receivers in reverse start order.
Cycles two and three release the first user of PHY2 before the second,
once with camera 3 first and once with camera 2 first. The MCU group
is stopped before receiver teardown in every case.
Each cycle must dequeue and requeue 303 buffers per sensor
within eight seconds, align 300 sets with at most three leading skips,
and match 150 successive type 224 pulses. Interrupting the test requests
cleanup. The 45-second alarm requests the same cleanup and cannot bound
an uninterruptible kernel operation. On any failure stop testing and
review private kernel logs, clock and regulator state before a retry.

Treat the reported rates as DMA completion rates. Frame IDs and tags link
them to hub pulses. FIFO read time is only a matching window. Neither
timestamp measures the start of exposure. No image quality or IMU
synchronization result follows from a pass.
