# Quest 1 tracking cameras

Linux streams all four tracking cameras together on a Samsung PVT Quest 1.
Each camera supplies 640 × 480 grayscale pictures at about 60 frames per
second. You can also take one still at a time or read the headset's own
factory calibration with a separate RAM image.

## How the parts fit together

The processor supplies power and a 24 MHz clock to each camera.
The [SyncBoss driver](../../../../drivers/iio/imu/oculus-syncboss.c)
carries camera requests over the same connection as head motion and
the wear sensor. Each reply must match the request number, message
type and length. Unsolicited sensor readings still go to IIO.

The [camera driver](../../../../drivers/media/platform/oculus/monterey-cameras.c)
asks which cameras are present, checks the chip ID on each channel,
then stops the camera clocks and releases the camera power requests
before sending command 41 to the hub. Loading the driver never starts
video. It does briefly power all four sensors.

For each sensor Linux enables I/O, analog and digital power in that order.
It sets the clock source to 24 MHz, enables it, waits 1–2 ms, enables the
output and waits another 1–2 ms. It repeats this for each of the four
sensors. The camera driver never resets the screens or changes brightness.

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

## Shared power and the first boot

The old test47 camera image left the bootloader driving the screens.
During a later test the right eye showed a pink band and the left showed
a white one. The bands grew brighter. The boot menu and Horizon still
displayed normally. The logs do not establish when the fault started or
what caused it. Retire that image.

Use the combined `pvt-sdc-vision` board for testing. Its startup script
loads the native display driver and asks Linux to check both outputs
together without showing a picture. If that fails, `load-cameras` stops.
The [display handoff](samsung-display.md#why-the-order-matters) still
differs from 4.4. The check alone cannot confirm that the lenses are dark.

The screens and cameras share L14, a 1.88 V supply. Each active screen
requests 32 mA and each active camera requests 105 mA. With both screens
on, starting all four cameras takes the request from 64 to 484 mA.
Releasing them leaves 64 mA. After both panels have completed a normal
shutdown their contribution is zero. A dark panel can still have power.
The separate camera-only board reserves 32 mA for the boot display for
as long as Linux leaves it in the bootloader's hands. The combined board
counts each active panel directly, without that extra fixed request.

On test49, two 30-second RAM boots left both lenses dark and returned
to fastboot. The first stopped before camera discovery because the kernel
suppressed part of the console log. On the second, the display check ran
over USB and all four sensor IDs passed. We did not start video. Linux
reported L14 enabled with no requested load before discovery and disabled
afterwards. The other three display supplies still reported enabled.

Test50 claims the inherited panel supplies before the first picture.
The combined RAM image requires L14 to be enabled with a 64 mA request
before marking the display ready. Check `/display-ready` instead of relying
on every message reaching the kernel log.

On the Samsung PVT headset, test50 reported both outputs disabled and
L14 enabled with 64 mA requested before discovery, immediately after all
four sensor IDs passed and again two seconds later. L22 was off at each
check. The display check passed over USB. The timed image returned to
fastboot with the same boot slot and retry counts. These snapshots
confirm the requests around discovery. They cannot tell us what the
voltage did between samples or explain the earlier bright bands.

## Take a photo

Follow the [sensor test setup](peripherals.md#sensor-ram-test), including
the target headset's own calibration. Use a separate output directory.
Build with the MSM8998 camera receiver and clock changes included.
This image keeps internal storage disabled.

```sh
grep -hv '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config \
    "$testdir/audio.config" "$testdir/sensors.config" "$testdir/panels.config" |
    awk '!seen[$0]++' > "$KBUILD_OUTPUT/fragment"
cat "$testdir/cameras.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-sdc-vision.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-vision "$KBUILD_OUTPUT/vision.img"
```

For a first supervised check, set `MONTEREY_TIMED_RETURN=1` on the
`boot-image.sh` command and use a separate output filename. That image
requests a return to fastboot 30 seconds after the startup script begins
display setup. It needs a running kernel. A kernel hang can prevent the
return. Use `fastboot boot` and keep the headset off your head. Check that
the screens go dark and that `test -f /display-ready` succeeds before
running `load-cameras`. Stop if either screen brightens unexpectedly.

For capture, use the untimed image on a fresh boot. Loading the drivers
and checking the format without a filename leaves the cameras idle.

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
| Finish | Send 47 with count 4. The port drops the camera clocks and supply requests before sending 41 without a payload. |

Commands 46 and 44 are one-way. Commands 3, 45, 47 and 41 return a
four-byte status in message 125. The control test also passed during a
second seven-second motion run with 6,959 samples and no gaps.

## Stream all four cameras together

Use the camera RAM image from [the still test](#take-a-photo). Its startup
script loads the memory driver shared with the display early. Waiting
for the USB prompt can let Linux give up on that driver. The loader
checks that memory translation is active before it registers the sensors.

Run the following at the USB prompt. The optional duration is in seconds,
from 1 to 60. The default is five seconds. No pictures are saved.

```sh
load-cameras
quad-stream 20
return-to-fastboot
```

Each sensor has its own decoder and output buffer queue. Sensors 2 and 3
share one physical input. Both use the same lane timing. The receiver uses
the MSM8998 v2 D-PHY 5.01 settings on this headset.

| Sensor | Physical input | Decoder and ISPIF line | Output |
| --- | --- | --- | --- |
| 0 | 0 | 0 | VFE0 RDI0 |
| 1 | 1 | 1 | VFE0 RDI1 |
| 2 | 2 | 2 | VFE1 RDI0 |
| 3 | 2 | 3 | VFE1 RDI1 |

The [stream test](../../../../tools/testing/overpressure/monterey/quad-stream.c)
sets `V4L2_CID_MONTEREY_GROUP_START` on sensor 0 before starting the queues.
This boolean control applies to the whole array and can change only while
idle. With the control on, each start arms a receiver. The fourth starts
SyncBoss. With the control off, the first receiver starts the array. In
both modes the last stop powers it down. The still tool selects the latter
mode explicitly.

Each camera counts its own pictures in header byte 89. One camera can
start a frame ahead of the others. Comparing absolute counts then rejects
valid pictures for the entire run.

The test looks for a common SyncBoss ID with tag 0 followed by tag 1 on
all four cameras. It can skip up to three startup frames on each camera
and reports those skips. From that point every local counter must advance
one step per frame, including the wrap from 255 to zero. All four IDs and
tags must agree and advance in order. Delivery must stay within 8 ms across
the four sensors. The test never changes the starting offsets midstream.

Use `test-camera-timing` to check the headers against the actual hub pulses.
Both tests reject runs under 90% of the expected 60 sets per second, counter
jumps, queue errors and unchanged image samples.

In an earlier RAM test, 20 seconds produced 1,198 complete sets with no
counter jumps or unmatched frames. The average time between the first
and last delivery was 668 µs and the longest was 704 µs. The motion sensor
recorded 6,959 samples over seven seconds during capture with no gaps.
Delaying the last two receivers by 45 ms previously left them silent.
All four delayed starts passed with group start enabled.

On a Samsung PVT restart, camera 0 delivered an extra tag 1 before the
first full pulse. The shared tag 0 on pulse 8 carried local counts 3, 2,
2 and 2. The four pictures arrived within 610 µs. Replaying the recorded
headers found the same pulse after skipping 2, 1, 1 and 1 startup frames.

Ten two-second captures with the new matcher passed the pulse check.
They delivered 1,163 complete sets. The two partial sets at the capture
boundary each contained one extra frame. The test discarded the images
on the headset.

## Camera timing and exposure

Each camera produces two pictures per SyncBoss pulse, one for each
frame tag. Tag 0 normally has a very short exposure. Tag 1 is the view
whose brightness we can change. The first frame can still have the
startup settings. Each camera delivers 60 pictures per second, including
30 with tag 1.

On each `monterey-ov7251-N` V4L2 sensor, `V4L2_CID_EXPOSURE_ABSOLUTE`
accepts 1 to 80 in steps of 100 µs. `V4L2_CID_ANALOGUE_GAIN` accepts
16 to 64 in sixteenths of unity gain. Defaults are 40 and 32, giving
4 ms and 2× gain. These limits cover the range checked on the headset.
Set both together with `VIDIOC_S_EXT_CTRLS` to send one update. Each
sensor keeps its own settings across stops. Changes while idle take
effect on the next start. While running, command 54 sends all four
pairs with tag 1. Updates to separate cameras can land on different
frames. Read the frame header to see which settings actually took effect.

The following check keeps images in RAM and prints only measurements.
Run it on the camera image after `load-cameras`. Keep the headset still
during the motion check.

```sh
test-exposure low
test-camera-timing 20 &
capture=$!
sleep 2
test-motion --still &
motion=$!
sleep 2
test-exposure default
sleep 3
test-exposure limits
sleep 4
test-exposure low
sleep 3
test-exposure default
wait "$motion"
wait "$capture"
```

The [exposure test](../../../../tools/testing/overpressure/monterey/test-exposure.c)
checks every sensor after each control change. The
[timing test](../../../../tools/testing/overpressure/monterey/test-camera-timing.sh)
compares the actual frame headers with the hub pulses. Check for these
tag 1 values in sensor order. One exposure tick is about 19 µs.

| Setting | Exposure ticks | Gain in sixteenths |
| --- | --- | --- |
| low | 53, 79, 105, 132 | 16, 20, 24, 28 |
| default | 211 on all four | 32 on all four |
| limits | 5, 53, 211, 421 | 16, 32, 48, 64 |

On the Samsung PVT headset this run matched 1,197 four-camera sets,
599 with tag 0 and 598 with tag 1. There were no missing frames or
unmatched pictures. All four sensors reported the requested changes,
then returned to their defaults. The motion sensor delivered 6,959
samples in seven seconds with no gaps. All four camera clocks stopped.

### Matching pictures to motion

The `syncboss-frame-sync` IIO buffer carries the 32-bit pulse counter
in `in_count0`, the four-bit sync ID in `in_count1` and a timestamp.
A full scan is two native 32-bit unsigned integers followed by a signed
64-bit timestamp in nanoseconds. In the 14-byte payload of hub message
224, bytes 1–8 carry the hub time in microseconds, bytes 9–12 carry the
counter and the bottom four bits of byte 13 carry the ID. Both numbers
are little-endian.

The motion and pulse buffers default to the same monotonic clock as
video. The driver aligns the newest sample in the first batch with its
arrival in Linux. It keeps that offset while either buffer is active.
The two buffers must use the same clock when running together. Both
startup orders worked. In a separate sample of 461 motion readings,
all 14 pulses fell between consecutive readings. The nearest reading
was at most 479 µs away.

In row zero of an eight-bit frame, the high four bits of byte 82 hold
the sync ID. The low four bits give the tag unless bit 1 of byte 80
is set, which means tag 0. Bytes 6 and 7 hold exposure ticks, high byte
first. Byte 3 gives gain in sixteenths. These fields agree with
[qcam's metadata notes](https://github.com/nicolas-riera/Quest1-SteamOS/blob/main/src/qcam/qcam.c#L123-L151).

The ID repeats every 16 pulses. The test finds the first matching ID
within 50 ms before delivery, then follows successive pulses and tags
in order. It checks that the four cameras agree. The V4L2 timestamps
still tell us when Linux received each picture.

## Position and rotation against a known target

We pointed the Samsung PVT headset at eight numbered squares on a
monitor and moved it side to side, then nodded it by hand. The headset
ran test50 from RAM. A separate program on the host used this headset's
factory lens settings and camera locations to work out where it was
relative to the screen. We discarded the pictures after extracting the
corners. The kernel supplied camera frames, timing pulses and motion
readings.

* **Capture.** In seven seconds the four cameras produced 417 complete
  sets with no unmatched frames. The largest gap between deliveries
  within a set was 335 µs. Linux reported both display outputs disabled
  and the shared L14 request at 64 mA before and after capture.
* **Movement.** We kept about five sets per second for analysis. All 35
  sampled sets gave a position and rotation using all four cameras.
  The estimated movement spanned 20.7 cm sideways, 5.2 cm vertically
  and 4.8 cm in depth. We did not independently measure the distance
  moved. An ARM64 replay in QEMU reproduced all 35 host C results
  from the measured corners.
* **Factory settings.** For each set we left out one camera, estimated
  the pose from the other three and predicted where the missing camera
  would see the corners. Repeating this for each camera gave 2,352
  comparisons. The median error was 2.3 pixels and 90% were within
  3.9 pixels on the 640 × 480 images. Camera 2 had the largest median
  error at 3.2 pixels. This checks agreement between cameras on this
  target. It does not establish absolute position accuracy.
* **Head turns.** We recorded 7,491 motion samples. In an offline replay
  we used the gyro to advance the last orientation and applied half the
  difference each time a camera estimate arrived. Before each correction
  the median difference from the next camera estimate was 0.30°. Holding
  the last camera orientation gave 0.98°. We used a nominal delay of
  one frame after each pulse for the second picture of the pair.

## What remains

We still need to measure when each exposure begins relative to its
pulse. A close match to gyro motion cannot establish that time. This
test used a known target and processed the data after capture. Live
position tracking in an ordinary room and recovery after losing sight
of the scene remain untested.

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
