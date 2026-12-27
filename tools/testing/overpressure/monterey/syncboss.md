# Quest 1 SyncBoss

Use the dedicated PVT B (08/0c) or PVT (08/0e) Samsung test DTB only after
confirming firmware grants BLSP12 access. Meta warns that inaccessible BLSP12
can hang the system. These trees do not enable display takeover or UFS.
Keep the headset off your face. Do not boot these host test outputs.

## Reference

Nicolas' Quest1-SteamOS at bc10346afe363385cd3daf7be8109496c3ac1858
pins Meta 6929f734ce0e602018790ff3a52dc7bad646af60 in
`tools/build-boot.sh`. The device build starts with `recon/kernel.config`
and adds `kernel/steamos.config`. The former enables MISCFIFO, SYNCBOSS,
SYNCBOSS_CAMERA_CONTROL and the separate SWD updater. Neither the applied
kernel patches nor the config additions modify SyncBoss or miscfifo.
`kernel/camera-csiphy-release.patch` changes the Qualcomm camera PHY driver.

The source is Meta's `drivers/staging/oculus/` tree. The SPI transport,
protocol, sysfs and camera control come from `mcu/syncboss/`. The private
FIFO comes from `miscfifo.c` and `include/linux/miscfifo.h`. The UAPI
comes from `include/uapi/linux/syncboss.h`. The SyncBoss files specify
GPL-2.0. For files without an SPDX tag the kernel's top-level COPYING
specifies GPL version 2 and the syscall exception for normal userspace.
Khalid Zubair's miscfifo credit is retained.

Meta's `arch/arm64/boot/dts/oculus/vs1-pvt{,-b}-sdc.dts` include
`vs1-dvt.dtsi`, `vs1.dtsi` and `vs1-camera.dtsi`. See also
`qcom/msm8998-blsp.dtsi` and `qcom/msm8998-pinctrl.dtsi`. The 7.2
`msm8998.dtsi` already supplies QUP6, IRQ 106, BAM 16/17 and TLMM 81–84.
Commit 3af49e7eb4a7 supplies the 8 MHz rate in `gcc-msm8998.c`.
The spi12 alias preserves the HAL path. The optional DTBs are explicit
make targets like the other Monterey test variants.

## Host checks

From the kernel checkout with ARCH=arm64, CROSS_COMPILE=aarch64-linux-gnu-,
an absolute KBUILD_OUTPUT, pylibfdt and dt-schema available, run the following.
Set OCULUS_KERNEL to Meta's 4.4 checkout.

```bash
mkdir -p "$KBUILD_OUTPUT"
cat arch/arm64/configs/monterey{,-syncboss}.config > "$KBUILD_OUTPUT/syncboss.inputs"
make O="$KBUILD_OUTPUT" KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/syncboss.inputs" alldefconfig
make O="$KBUILD_OUTPUT" -j4 W=1 drivers/misc/syncboss/
make O="$KBUILD_OUTPUT" -j4 Image headers qcom/msm8998-oculus-monterey-pvt{,-b}-sdc{,-syncboss}.dtb
testdir=tools/testing/overpressure/monterey
python3 "$testdir/check-syncboss.py" "$KBUILD_OUTPUT"
for headers in "$OCULUS_KERNEL/drivers/staging/oculus/include/uapi" "$KBUILD_OUTPUT/usr/include"; do
    gcc -std=c11 -Wall -Werror -I"$headers" -fsyntax-only "$testdir/syncboss-uapi.c"
done
dt-doc-validate Documentation/devicetree/bindings/misc/oculus,{camera,syncboss}.yaml
dt-validate -s Documentation/devicetree/bindings -l oculus,syncboss:oculus,camera \
    "$KBUILD_OUTPUT"/arch/arm64/boot/dts/qcom/*monterey*syncboss.dtb
```

## Compatibility and limits

* The four HAL misc devices are `/dev/syncboss0`, `/dev/syncboss_stream0`,
  `/dev/syncboss_control0` and `/dev/syncboss_powerstate0`. NSYNC is
  conditional on a separate GPIO absent on both boards. The sysfs group is
  `/sys/devices/virtual/misc/syncboss0/spi/control`. The TE clock is
  `/sys/bus/spi/devices/spi12.0/control/te_timestamp`. See Nicolas'
  `docs/tracking-ipc.md` sections 1.2 and 6, `docs/syncboss-imu.md`,
  `device/holo-android-tracking.sh`, `src/sbimu/sbimu.c` and `src/qcam/qcam.c`.
  The kernel UAPI uses fixed-width Linux types including a one-byte
  from_driver field. The stream filter takes MCU packet types. The
  filter skips the driver prefix before matching, correcting a 4.4 bug. A
  selection of 0x50 requests headset IMU packets, which libsyncboss decodes
  as record type zero. An empty selection keeps all stream packets. See
  Nicolas' `docs/controllers-native.md` sections 2 and 3. Verify filtered
  and unfiltered consumers separately on hardware.
* Normal transfers use spi_sync and spi->rt. Linux owns controller callbacks,
  runtime PM and DMA mapping. A bus mutex cannot span different open/close
  tasks. The vendor fastpath bypasses SPI core mapping and is absent from
  these boards' DT. Its attribute reads zero and rejects nonzero writes with
  EOPNOTSUPP. BOOTTIME pacing, MONOTONIC TE timestamps, retry and shutdown
  packets follow Meta. Userspace still sets transaction_length before open.
* The installed Monado client requests a 1,000 µs SPI period, a 30 µs
  minimum gap and 248 bytes at 8 MHz. The worker uses usleep_range() for
  the remaining fraction of a millisecond. Both SyncBoss configurations
  enable high-resolution timers, as in Nicolas' `recon/kernel.config`.
  With only the 250 Hz periodic tick, timer expiry can take 4 ms. Check
  `clock_getres(CLOCK_MONOTONIC)` after boot and measure delivery under
  load. A fine clock resolution alone cannot establish a sample rate.
* Descriptor GPIOs use active-low reset and active-high wake and TE. L28 is
  fixed at 1808000 microvolts in DT for both consumers, with the BOB parent
  used by Monterey audio. Only fitted supplies are requested. Reset stays
  asserted until the first MCU client. Proximity calibration uses that
  headset's PROX_PS_CAL_VERSION, PROX_PS_CANC, PROX_PS_THDL and PROX_PS_THDH
  from the firmware loader. No calibration or firmware is included.
* Camera probe and release commands still control four sensors. Platform
  nodes replace the downstream CCI children. Descriptor inputs, regulator
  votes and common clocks replace Qualcomm camera helpers. VIO, VANA and
  VDIG precede the 24 MHz source and gate with 1 ms after each clock.
  The PVT boards do not request the EVT-only temperature workaround.
  The optional [PVT B camera configuration](cameras.md) connects these
  sensors to CAMSS via V4L2. The SyncBoss-only trees have no capture graph.
  Running MCU firmware is required. The downstream camera_init_v4l2 session,
  ttyHS99 UART and SWD firmware updater are absent.
* The driver is built in with manual SPI unbind suppressed. Opens report
  ENODEV until probe finishes. Resume work takes its
  own mutex. Error paths balance supply votes, IRQs and pending transfers.
  The checksum index covers the full 512 bytes. Reject frames too small for
  shutdown, empty or oversized writes, short event payloads and records
  exceeding the one-byte FIFO length. Bound packet headers before access.

## Device evidence still needed

Host checks cannot establish electrical timing, firmware access or HAL
compatibility. With separate hardware approval, compare effective transaction
length, clock, period and minimum gap on 4.4 with the HAL active. Measure
mode 3 SCLK and CS, wake/reset timing, FIFO filtering, suspend, reopen and
power events. Confirm camera supply and MCLK timing and the camera count.
Check GPIO10 ownership before combining with display. Verify TE deltas
against an active panel. With tracking stopped compare a five-second sbimu
run to Nicolas' 4988 samples and zero timeouts. Check timestamp gaps, gravity,
gyro bias and rejection counters. No hardware result is implied by a build.

## Passive Touch and headset IMU checks

Build the [Touch check](syncboss-touch.c) with the exported kernel headers.
Running it without arguments tests synthetic records only.

```bash
testdir=tools/testing/overpressure/monterey
gcc -std=gnu11 -Wall -Werror -I"$KBUILD_OUTPUT/usr/include" \
    "$testdir/syncboss-touch.c" -o "$KBUILD_OUTPUT/syncboss-touch"
"$KBUILD_OUTPUT/syncboss-touch"
```

For a separately approved, off-head test on PVT B, cross-compile with
`aarch64-linux-gnu-gcc -static` in place of `gcc`. Use the corrected stream
filter and an already running native Monado session with its normal
firmware checks and two known paired Quest 1 controllers. Keep the pairing
page closed. Do not start another library client, change firmware policy,
or run this during service startup, a restart or sleep. A stream handle
can block the sensors HAL's exclusive startup check.

`syncboss-touch --observe` opens a private
read-only stream for five seconds, selects MCU types 0x8f and 0x93 on
that descriptor and discards records queued before the filter took effect.
It sends no commands. Wake each paired controller with a normal button.
The program prints aggregate counts only. As described in Nicolas'
`docs/controllers-native.md` sections 2–4 at the revision above, the
LCON type and side follow the opaque ID. Other Pulsar data is counted
separately. Changes can be zero if both hands were already connected.

Exit 0 means both LCON sides were seen, 4 means insufficient evidence
(including an idle radio or the old filter), 1 means an error and 2 means
invalid arguments. Counts only verify transport. Check fresh per-hand
presses, releases, motion and reconnection in the existing runtime
separately. The program cannot establish pairing, firmware acceptance or
a valid pose.

For a separate check during a stable session in direct IMU mode, run
`syncboss-touch --observe-imu` under the same precautions. It requires
no controllers and filters just MCU type 0x50. The wire layout follows
Nicolas' `docs/syncboss-imu.md`. The five-second summary includes the
sample count, MCU rate, intervals of at least 1.5 ms, longest interval
and mean sensor axes in g and degrees/s. Host read intervals are measured
separately to spot bursts. A delay of 3 ms or more may also reflect
scheduling of the observer. Compare stationary gravity and
then one slow rotation per axis with Monado's default mapping
`-y,-x,-z`. Keep measurements private.

Exit 0 requires 4,750–5,250 samples, 950–1,050 Hz by MCU time, strictly
increasing timestamps, finite axes and no long interval. A rate or gap
outside this screen returns 4. Malformed data or a timestamp regression
returns 1. This checks delivery on an independent descriptor. Compare
Monado's own sample counts and FIFO warnings over the same period.
Neither transport check proves a valid OpenXR pose.
