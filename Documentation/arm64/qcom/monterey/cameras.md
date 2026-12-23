# Quest 1 tracking cameras

Linux captured a separate 640 × 480 grayscale photo from each of the four
tracking cameras on a Samsung PVT Quest 1. All four sensors start together.
The test reads one at a time, so the pictures show different moments.

## How the parts fit together

The processor supplies power and a 24 MHz clock to each camera.
The [SyncBoss driver](../../../../drivers/iio/imu/oculus-syncboss.c)
carries camera requests over the same connection as head motion and
the wear sensor. Each reply must match the request number, message
type and length. Unsolicited sensor readings still go to IIO.

The [camera driver](../../../../drivers/media/platform/oculus/monterey-cameras.c)
asks which cameras are present, checks the chip ID on each channel,
then releases the cameras and turns off their clocks. The power line
shared with the screens stays on. Loading the driver never starts video.

Two details matter when repeating this work.

* The MSM8998 clock fixes must be present. The divided multimedia source
  should report 300 MHz. Each camera clock uses 2/25 of that. The original
  driver reported 600 MHz when asked for 24 MHz. The camera driver refuses
  to enable the clocks at the wrong rate.
* [Meta's board file](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-camera.dtsi#L202-L346)
  lists power requirements for each sensor separately. The array requests
  320 mA on the analog line and 420 mA on the digital line while powered.
  These are load requests. We did not measure current draw. With the
  lower requests, starting the cameras made even the chip IDs read as zero.
  A fresh RAM boot restored detection.

## Take a photo

Follow the [sensor test setup](peripherals.md#sensor-ram-test), including
the target headset's own calibration. Use a separate output directory.
Build with the MSM8998 camera receiver and clock changes included.
This image keeps internal storage disabled.

```sh
grep -hv '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config \
    "$testdir/audio.config" "$testdir/sensors.config" > "$KBUILD_OUTPUT/fragment"
cat "$testdir/cameras.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-sdc-cameras.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-cameras "$KBUILD_OUTPUT/cameras.img"
```

Use `fastboot boot` with the resulting image. At the USB prompt on a
fresh boot, run the following commands. Loading the drivers and checking
the format without a filename will leave the cameras idle.

```sh
load-cameras
dmesg | grep monterey-cameras
still 0
```

Point the headset at a well-lit scene. Run one command for each view you
want. The test refuses to overwrite a file. It lets the sensor settle,
then saves the brightest of eight frames because SyncBoss alternates
short and long exposures.

```sh
still 0 /cam0.pgm
still 1 /cam1.pgm
still 2 /cam2.pgm
still 3 /cam3.pgm
test-motion --still
```

The images are private and exist only in RAM. Copy any you want to keep
before running `return-to-fastboot`. For example, run `base64 /cam0.pgm`
at the USB prompt, save just the encoded lines on the host and decode them
with `base64 -d < cam0.b64 > cam0.pgm` on Linux. Compare `sha256sum` on
both ends. Each file should be 307,215 bytes including its PGM header.

## What passed on the headset

The receiver needs **640 × 481** bytes at a stride of 640. Row zero
contains frame information. The [still test](../../../../tools/testing/overpressure/monterey/still.c)
leaves it out of the photo. Allocating only 480 rows caused a memory fault
on the first test. After including the extra row, all four captures passed
without a fault. All four camera clocks stopped afterward. The next motion
test recorded 6,959 samples in seven seconds with no gaps.

Look for `Found four OV7251 tracking sensors`. Loading the module alone
does not confirm success. On test47 all 30 repeated checks passed, including
ten during a seven-second motion test. Linux recorded 6,959 motion samples
with no gaps longer than 1.5 ms. QEMU checks module loading and the USB
console. It cannot stand in for the real sensors.

## What the separate start and stop test proved

The test used the command layout from the headset's own libraries.
[Nicolas Riera's qcam](https://github.com/nicolas-riera/Quest1-SteamOS/blob/main/src/qcam/qcam.c)
also documents the order of operations. The following numbers are decimal
except for register addresses, chip IDs and the camera mask.

| Action | Command and response |
| --- | --- |
| Discover | Send 40. Reply 70 contained the mask `0x0f`. |
| Read a sensor | Send 51 with the camera index and a little-endian 16-bit register address. Reply 72 contains one byte. Registers `0x300a` and `0x300b` gave `0x7750` on each channel. |
| Set up | Send 3 with setting 140 and value 8 for eight bits per pixel. Send 46 with count 4 and wait 120 ms. Registers `0x3808` through `0x380b` showed 640 × 480 in the initial setup test. |
| Set timing | Send 3 with setting 137 and a little-endian 32-bit period of 33,333 µs. Send 3 with setting 141 and value 1 for frame tags. |
| Start together | Send 44 with count 4. After 60 ms, register `0x0100` read 1 on all four sensors. |
| Stop together | Send 45 with count 4. After 40 ms, the same register read 0 on all four. The high byte of the chip ID stayed valid before, during and after streaming. |
| Finish | Send 47 with count 4, then 41 without a payload. Drop the camera clocks and supply requests. |

Commands 46 and 44 are one-way. Commands 3, 45, 47 and 41 return a
four-byte status in message 125. The control test also passed during a
second seven-second motion run with 6,959 samples and no gaps.

## What remains

Sensors 0 and 1 each have their own input. Sensors 2 and 3 share input 2
and use separate decoders. The receiver uses the MSM8998 v2 D-PHY 5.01
settings on this headset. Next, receive all four views at once, match the
frame times to motion readings and apply the headset's own calibration.

## Read the camera libraries from RAM

This separate image is for inspecting an unlocked Samsung PVT headset.
Use a fresh output directory and the [base build setup](README.md).
The test needs sfdisk, mkfs.ext4 and QEMU. The normal camera image and
the reader use different board descriptions and RAM disks.

```sh
grep -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config > "$KBUILD_OUTPUT/fragment"
cat "$testdir/reader.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-sdc-reader.dtb
"$testdir/test-reader.sh" "$KBUILD_OUTPUT" "$busybox"
MONTEREY_READER=1 "$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
```

Check the current slot with `fastboot getvar current-slot`. For slot B,
use the commands below. For slot A, change both slot arguments to `a`.
Set `port` to the USB serial device for the RAM reader on the host.

```sh
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-reader-b "$KBUILD_OUTPUT/reader.img"
fastboot boot "$KBUILD_OUTPUT/reader.img"
python3 "$testdir/fetch-camera-libs.py" "$port" b "$KBUILD_OUTPUT/private-libs"
```

The reader sets the disks read-only, mounts the selected system partition
without journal replay, copies four named files into RAM and unmounts it.
It exposes three USB commands. `status` reports progress, `fetch` sends
the copies and `back` returns to fastboot. The host verifies the files and
sends `back` on success. If the transfer fails, send `back` followed by
a newline on the serial port. Keep the files private and outside Git.
The kernel driver does not load them.

The QEMU test compares the whole temporary disk before and after the
transfer. It also checks that an unrelated file and a symbolic link
are skipped. On the headset, test48 read all four libraries from slot B.
Fastboot reported the same slot and retry counters after the test.

## Get the headset's factory camera calibration

Use the reader build above. The camera test image keeps storage disabled.
[Nicolas Riera's tracking notes](https://github.com/nicolas-riera/Quest1-SteamOS/blob/main/docs/tracking-6dof.md)
explain why the partition name is surprising. Horizon mounts the partition
called `private` at `/persist`. We confirmed the factory file on the Samsung
PVT Quest 1. The calibration mode copies only
`calibration/camera_calibration_v2.json` from that partition. It ignores
the separate directory of online adjustments. No Android boot is needed.

Use a private working directory outside Git for the serial and calibration.
Connect only the intended headset in fastboot. Set `port` to the USB serial
device that appears after the temporary boot.

```sh
umask 077
"$testdir/test-reader.sh" "$KBUILD_OUTPUT" "$busybox" calibration
python3 "$testdir/test-camera-calibration.py"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-reader-calibration "$KBUILD_OUTPUT/factory.img"
private=$(mktemp -d "$KBUILD_OUTPUT/factory.XXXXXXXX")
fastboot devices | awk '$2 == "fastboot" {print $1}' > "$private/serial"
test "$(wc -l < "$private/serial")" -eq 1 &&
    fastboot -s "$(cat "$private/serial")" boot "$KBUILD_OUTPUT/factory.img"
python3 "$testdir/fetch-camera-libs.py" "$port" calibration "$private/files" \
    --serial-file "$private/serial"
```

The transfer tool checks the checksum, factory source and headset serial.
It expects camera IDs 0 through 3, each with an OV7251, a 640 × 480 image,
a symmetric pinhole projection, eight Fisheye62 coefficients and a valid
rotation in the 4 × 4 `DeviceFromCamera` transform. The extra frame header
is outside those image coordinates. The test unit passed these checks.
Keep the file with this headset only. It belongs in the tracking application.
The kernel does not need to interpret the lens model.
