# Quest 1 radios, sound and controls

The [radio test](#radio-results) reached a Wi-Fi router while Bluetooth was scanning.
The volume buttons can be tested independently of sound.
The [wear sensor](#wear-sensor) reports changes through the SyncBoss sensor hub.
For sound we need both Qualcomm’s audio processor and the C-Media chip.

These notes cover the Samsung [PVT](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-pvt-sdc.dts#L16) (0x0e).
The [4.4 capture](live-fdt.dts) came from a [PVT B](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-pvt-b-sdc.dts#L16)
(0x0c). Both inherit [Meta’s DVT changes](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L14).
The 4.4 driver bindings confirm which drivers attached on PVT B. The
7.2 results below apply to Samsung PVT only.

## Status and camera lights

The light beside Power is a multicolour status LED. It starts off.
Linux exposes it as `rgb:status` and leaves the choice of colour to
userspace. On Samsung PVT, the channels are blue, green, red in that
order and the maximum brightness is 511. To show red for two seconds
on the RAM image, first check the order and range.

```sh
led=/sys/class/leds/rgb:status
cat "$led/multi_index" "$led/max_brightness"
echo "0 0 511" > "$led/multi_intensity"
echo 140 > "$led/brightness"
sleep 2
echo 0 > "$led/brightness"
```

The side light cycled through red, green, blue and white while the
front light stayed dark. The fan kept running throughout.

On a separate [camera test](cameras.md) boot, the white front light
came on during each four-second burst and went dark in the gap.
No separate light command was needed. All four cameras delivered frames
both times. The first burst matched 237 sets of four frames. The second
matched only one set and left 946 frames unmatched.

## Lens spacing (IPD)

The slider changes the distance between the lens centres. It cannot
measure the wearer's pupils. The Samsung PVT test headset reported
about 59.1 to 69.9 mm as the slider moved between its stops.

Both Samsung boards inherit [Meta's voltage input](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L159-L171).
The 4.4 live tree and the sensor service in the test headset's saved
system image agree on PM8998 channel 0x17. The rev2 ADC calls it
`ADC5_GPIO6`. This is an analogue channel number. Leave the digital
Volume Up pin alone. The Linux device tree uses 1:1 absolute scaling,
200 µs settling and decimation 1024 (register setting 2).

The slider and the audio codec share the PM8998 L18 supply. The
[4.4 driver](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/iio/adc/qcom-rradc.c#L1364-L1376)
keeps it on at 3.312 V. The Quest board description does the same so
the slider works even when the codec is off.

The kernel exposes a voltage through IIO. This Qualcomm driver returns
microvolts in `in_voltage_ipd_sensor_input`. Use the label to find the
input because the IIO device number depends on probe order. The
[RAM test](../../../../tools/testing/overpressure/monterey/check-ipd.sh)
converts the voltage to millimetres outside the kernel.

### Test the slider

Build the [USB RAM test](README.md#linux-72-ram-test) with the rev2 ADC
change and the matching board description. Use the plain `pvt-sdc`
image on the Samsung PVT test headset. Storage stays disabled.

* For a voltage check, leave `IPD_CAL` unset.
* To check distance, set `IPD_CAL` before running `ramdisk.sh` to the
  private `ipd/` folder from **this headset's** Overpressure extraction.
  Keep the resulting image private. QEMU always uses invented values.
* After boot, run `check-ipd` once. Run `check-ipd 150` and gently slide
  from one end to the other and back over about 15 seconds. Pause at
  both ends. Check that readings repeat and that Volume Up still works.

The four factory files are `IPD_MIN` and `IPD_MAX` in millivolts and
`IAD_MIN` and `IAD_MAX` in millimetres of travel. The test follows
[Nicolas Riera's lens notes](https://github.com/nicolas-riera/Quest1-SteamOS/blob/main/docs/quest1-lens.md#ipd--iad-physical-slider).
It limits the reading to the calibrated range, converts each voltage
to a resistance ratio, interpolates the travel and adds 54.6 mm.
Compare the results with the headset's own readings before using this
conversion for rendering.

### Slider results

Without L18 the input stayed near 1 mV and the reported spacing stuck
at the lower limit. With L18 on, the same RAM test used the four
settings that Overpressure copied from this headset. It recorded 799
readings, repeated travel in both directions and a Volume Up press
and release. The last 150 readings at rest spanned just 0.01 mm.

Some readings jumped back by more than 1 mm during movement. Check
how the headset software handles those jumps before using the values
to move the rendered view. The test did not independently measure
the physical distance between the lenses.

QEMU checks both ends, a point between them, missing and invalid
calibration and ambiguous inputs.

## What to collect

Use the working 4.4 system or a local firmware backup. Start with a read-only
inventory of firmware names, symlink targets and boot messages. Keep device
files, addresses and calibration private. The RAM image can carry test
copies of the required firmware while internal storage stays disabled.

| For | Look for |
| --- | --- |
| Radios | The running firmware build, modem loader and image, WLAN chip and board IDs, matching board data, Bluetooth ROM version and patch names |
| Sound | `adsp.mdt` and its segments, `CM710X.bin` with this capitalization, ALSA card name, mixer settings and audio profiles for speakers, headphones and capture |
| Wear sensor | The four [calibration files](#sensor-ram-test) from the **target headset itself**. |

Record names and hashes by board revision. For split Qualcomm images keep
the matching `.bNN` files together with each `.mdt`. Check what 7.2 requests
before choosing files. The names below come from driver code.

The test35 image leaves most of these drivers off. Its device tree already
reserves memory for the modem, its loader, Wi-Fi and the audio processor.
Enable each feature separately and keep USB recovery working throughout.

## Volume buttons

The [Quest board description](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi)
uses the standard Linux input drivers. A desktop or audio service can use
these events to change the volume when sound is available.

| Button | Wiring | Linux input device | Key code |
| --- | --- | --- | --- |
| Volume Up | [PM8998 GPIO 6](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm/boot/dts/qcom/msm8998-mtp.dtsi#L585), active low with 15 ms debounce | `gpio-keys` | `KEY_VOLUMEUP` (115) |
| Volume Down | [PM8998 RESIN](live-fdt.dts#L716) | `pm8941_resin` | `KEY_VOLUMEDOWN` (114) |
| Power | [PM8998 power input](live-fdt.dts#L707) | `pm8941_pwrkey` | `KEY_POWER` (116) |

Volume Down needs an explicit key code because its [driver](../../../../drivers/input/misc/pm8941-pwrkey.c#L342)
defaults to Power. The [long-press reset](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-misc.dtsi#L48)
settings are unchanged.

On the Samsung PVT headset, `monterey-test41` recorded all seven taps in
order. Every tap produced exactly one press and one release on the expected
device. Two successive Volume Down presses were only 222 ms apart. The
headset returned to fastboot with the boot slot and retry counts unchanged.

| Button | Time from press to release, rounded to milliseconds |
| --- | --- |
| Volume Up | 100, 116, 136 |
| Volume Down | 87, 92, 164 |
| Power | 13 |

To repeat the test, find the input devices in `/proc/bus/input/devices`
and record their `/dev/input/event*` streams together. The event numbers
can change between boots. Tap Up three times, Down three times and Power
once briefly. Check for one press (1) and one release (0) on the right
device per tap, with no events from the other buttons.

## Bluetooth and Wi-Fi

Both use the **WCN3990**. The [Samsung PVT radio board](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-radios.dts)
enables the serial port, Wi-Fi and modem. Storage, the GPU and the display
drivers stay off. The normal test boards are unchanged.

Meta [warns that moving the modem memory breaks both](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-reserved-memory.dtsi#L41).
[Monterey already reserves](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi#L256)
48 MiB at `0x8cc00000`. Keep it there. Check the separate 1 MiB WLAN shared
area and the modem image size before starting the radio firmware.

Compare [Meta’s power wiring](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm/boot/dts/qcom/msm8998-mtp.dtsi#L16)
with the [7.2 example](../../../../arch/arm64/boot/dts/qcom/msm8998-mtp.dts#L35).
Both radios use L7, L17 and L25 and the RF clock. Wi-Fi also uses L5.
Meta’s [Bluetooth power driver](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/bluetooth/bluetooth-power.c#L562)
requests power from S3, S5 and the BOB regulator’s first control pin.
The test board uses Meta’s S3 vote. S5 feeds L7 and BOB feeds L25 through
the regulator tree. Linux shares the RF clock vote between the two radios.
The BOB control pin still needs checking.

### Bluetooth

Bluetooth uses `blsp1_uart3` at `0xc171000` with flow control on GPIOs
45–48. [UART2 belongs to SyncBoss](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L1086).
The 4.4 PVT B boot log records controller version `0x02140201`, a switch
to 3,000,000 baud and downloads of `qca/crbtfw21.tlv` and `qca/crnv21.bin`.
The [7.2 driver](../../../../drivers/bluetooth/btqca.c#L818) selects files
by the version it actually sees.

Check for a stable, valid controller address before pairing. Keep addresses
private. Pair a known accessory and reconnect after a power cycle to test
ordinary Bluetooth. Touch tracking is separate.

### Wi-Fi

Wi-Fi talks to firmware running on a separate processor inside the Snapdragon.
The modem processor must answer before Linux can find a network.

The [4.4 tree](live-fdt.dts#L4294) disables its ath10k node. Meta uses
[ICNSS](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/soc/qcom/icnss.c#L1502) and the
[Oculus WLAN profile](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/qcacld-3.0/configs/default.oculus_defconfig#L19).
On 7.2 use [the integrated Wi-Fi node](../../../../arch/arm64/boot/dts/qcom/msm8998.dtsi#L4283)
and `ATH10K_SNOC`.

The [startup script](../../../../tools/testing/overpressure/monterey/start-wifi.sh)
checks three services before starting the [modem processor](../../../../drivers/remoteproc/qcom_q6v5_mss.c#L2376).
`rmtfs -r` serves blank files in RAM (14), `tqftpserv` supplies the Wi-Fi
firmware (4096) and `diag-router` handles diagnostics (4097). Without the
last service the modem watchdog fired after 61 seconds and twice more at
32-second intervals. Recovery also logged a memory access fault. The
[MSM8998 Wi-Fi discussion](https://gitlab.com/msm8998-mainline/linux/-/issues/26)
suggested checking diagnostics. The test now stops at a modem crash.

### Radio results

These tests used temporary boots with internal storage disabled.

* **Wi-Fi** joined a 5 GHz WPA2 network on test38, got an address by DHCP
  and reached the router. With diagnostics running, all 26 pings with
  Bluetooth scanning arrived, then all 26 with Wi-Fi power saving on.
  All 36 larger pings (1,400 bytes each) arrived while Bluetooth switched
  off and on. Linux chose a random Wi-Fi address at startup.
* **Factory Wi-Fi address** matched Horizon on two test40 RAM boots.
  We checked the Wi-Fi service’s factory address against the headset’s
  own MAC field in `dumpsys wifi` with randomization off. Linux reported
  the same value for the radio and `wlan0` before and after passive scans
  (33 and 35 access points). It also survived an interface restart on the
  second boot. Both boots ended in fastboot with unchanged slot state.
  These scans did not require joining a network.
* **Reconnecting** failed on test38. Removing a key took three seconds
  and the modem crashed. We tested test39 with the separate
  [Snapdragon driver fix](https://github.com/spacedouut/linux/pull/6)
  at `5d4f084a15fc`, based on [Michael Auer’s WCN3990 series](https://lore.kernel.org/linux-wireless/20261210205251.1753951-1-mick@yoxcu.de/).
  The four disconnect commands returned in 0.16–0.22 seconds. All four
  reconnects to the 5 GHz WPA2 network succeeded and all 20 router pings
  returned. One round ran with Bluetooth scanning. We also cancelled a
  scan and a connection during authentication and left Wi-Fi disconnected
  for over a minute before the last retry. The modem stayed up through
  shutdown of both radios. There were no key timeouts or memory faults.
* **Bluetooth** used the test headset’s own address. Disabling the serial
  sleep handshake on both ends kept the controller responsive after idle.
  On test43, a Samsung PVT headset [paired with a Logitech MX Mechanical
  Mini](#pair-a-bluetooth-keyboard) over Bluetooth Low Energy. Linux saw
  64 Space presses and 64 releases. Switching Bluetooth off disconnected
  the keyboard but kept the pairing. Once Bluetooth was on and the keyboard
  woke up, it reconnected without a command or another code. Three more
  taps gave exactly three presses and three releases.
  [Touch controllers](#touch-controllers) have a separate test.
* **Both together** on test39 saw 38 Wi-Fi access points and 350 Bluetooth
  Low Energy reports in the first scan. After three Bluetooth power cycles
  and three Wi-Fi interface cycles, the next scan saw 36 and 295. Reports
  can repeat. At 100 seconds the modem was still running, with no crash or
  memory fault in the log.

### Radio RAM test

Use an ARM64 BusyBox and the [same host tools](README.md) as the other
RAM tests. Run from the kernel root with a fresh output directory.

```sh
umask 077
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/radios"
testdir=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config > "$KBUILD_OUTPUT/fragment"
cat "$testdir/radios.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules
make CHECK_DTBS=y qcom/msm8998-oculus-monterey-pvt-sdc-radios.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-radios "$KBUILD_OUTPUT/radios.img"
```

Set these optional variables before running the scripts. Keep the inputs
and the finished image private and outside Git.

* `RADIO_SYSROOT` points to an extracted ARM64 Ubuntu 26.04 tree. Include
  BlueZ’s `btmgmt`, `iw`, `wpa_supplicant`, `wpa_cli`, `qrtr-lookup`, `rmtfs`,
  `tqftpserv` and the libraries listed in [ramdisk.sh](../../../../tools/testing/overpressure/monterey/ramdisk.sh).
  Build [diag-router](https://github.com/linux-msm/diag/tree/23c12c167e93215853af4e59c021551767f6fec8)
  for ARM64 with libqrtr and `make HAVE_LIBUDEV=0 diag-router`. Put it in
  `usr/bin/`. QEMU checks module loading, tool startup and USB loopback.
  It omits the firmware and cannot exercise the physical radios.
  For pairing, include the ARM64 packages `bluez`, `dbus-daemon`,
  `dbus-bin` and their shared libraries. When `dbus-daemon` is present
  the test image also includes BlueZ and a local, root-only D-Bus.
  QEMU checks that the service answers and that `/dev/uhid` exists.
* `RADIO_FIRMWARE` points to an uncompressed firmware directory. For
  Bluetooth supply `qca/crbtfw21.tlv` and `qca/crnv21.bin`. For Wi-Fi add
  `regulatory.db` and `regulatory.db.p7s` at the root. Put `mba.mbn`,
  `modem.mdt`, its matching `modem.bNN` segments and `wlanmdsp.mbn` in
  `qcom/monterey/`. Put Ubuntu’s `firmware-5.bin` and the Quest’s
  `bdwlan.bin` (as `board.bin`) in `ath10k/WCN3990/hw1.0/`. The 4.4 log
  confirms the board file name. The [packer](../../../../tools/testing/overpressure/monterey/radio-files.py)
  checks segment sizes and reserved memory. Verify board data separately.
* `RADIO_BT_ADDRESS` points to a text file with the **target** headset’s
  own Bluetooth address in colon-separated hexadecimal. The packer adds
  it to a temporary copy of the device tree. Never use another unit’s address.
* `RADIO_WIFI_ADDRESS` points to a separate file in the same format with
  the **target** headset’s factory Wi-Fi address. Use the device MAC from
  Horizon. Avoid the access point’s BSSID and randomized network addresses.
  Keep the files and image readable only by their owner. The packer writes
  Wi-Fi bytes in the order shown and Bluetooth bytes in reverse order.
  Without the Wi-Fi file, this headset gets a random address at startup.

The [driver](../../../../drivers/net/wireless/ath/ath10k/core.c#L3452)
reads `local-mac-address` from the temporary tree. The [binding update](https://github.com/spacedouut/linux/pull/8)
allows the standard six-byte value. To check privately after `start-wifi`,
compare `/sys/class/ieee80211/phy0/macaddress` and
`/sys/class/net/wlan0/address` with the factory value. Repeat after
rebooting the same image. Never publish the output or reuse a personalized
image on a second headset.

### Pair a Bluetooth keyboard

The test43 RAM image supports Bluetooth keyboards through BlueZ and
Linux’s HID input drivers. The headset keeps the pairing in memory.
Switching Bluetooth off and on keeps it. Rebooting the headset clears
it, so choose an unused slot on a multi-device keyboard.

1. Run `start-bluetooth` at the USB prompt. Run `bluetoothctl --agent DisplayOnly`
   and enter `power on`, `default-agent` and `scan le`. Check the headset
   address privately against the one used to build the image.
2. Put the keyboard into pairing mode. Wait for its name (the MX Mechanical
   Mini showed up as `MX MCHNCL M`), then enter `pair ADDRESS` using the
   matching device address. Type the displayed digits on the **keyboard**
   and press Enter. Keep the code private. If it expires, start pairing
   again and use the new code.
3. Enter `scan off`, then `info ADDRESS`. Check that the keyboard is paired,
   bonded and connected. Use `trust ADDRESS` for that keyboard only.
   Check that a new keyboard appears in `/proc/bus/input/devices`.
4. Test a few Space presses, then use `power off` and `power on`.
   Wake the keyboard. If needed, use `connect ADDRESS`. Check input
   again without entering a second pairing code.

### Scan without pairing

At the USB prompt, run `load-radio bt`, wait for the firmware download and
check the address privately with `btmgmt info`. Enable Low Energy before
powering on with `btmgmt -i 0 le on` and `btmgmt -i 0 power on`. Use
`timeout 8 btmgmt -i 0 find -l` for a short scan.

### Start Wi-Fi

`load-radio wifi` alone leaves the modem offline. Run `start-wifi` to load
the drivers, start the services and wait for `wlan0`. Run `ip link set wlan0 up`
and `iw dev wlan0 scan passive`. No network is selected automatically.
Provide network settings privately in RAM for an association test. Keep
scan output and network identifiers out of public logs. Check for modem
crashes and memory faults in `dmesg` and use `return-to-fastboot` to finish.

### Repeat the Wi-Fi disconnect test

Use the radio image with the [WCN3990 fix](https://github.com/spacedouut/linux/pull/6).
Start `wpa_supplicant` with its control socket in `/tmp/wpa`. Join a known
network, get a DHCP lease and confirm the router responds to pings. Keep
the lease during the test. Run these commands from the USB console.

```sh
wifi() { wpa_cli -p /tmp/wpa -i wlan0 "$@"; }
wifi status | grep '^wpa_state='
wifi disconnect
sleep 5
wifi status | grep '^wpa_state='
cat /sys/class/remoteproc/remoteproc0/state
```

Expect `COMPLETED`, then `DISCONNECTED` with the modem still `running`.
Stop if the modem crashed. Otherwise run `wifi reconnect`, wait for
`COMPLETED` again and ping the router five times. Repeat while Bluetooth
is scanning. Check the kernel log for key removal timeouts, modem crashes
and memory faults after each round.

## Speakers, microphone and headphones

### Speaker results

On the Samsung PVT Quest 1, Linux played a low tone on the left speaker
and a higher tone on the right. The listener heard both tones and confirmed
the sides on the replay. Each four-second run finished all 192,000 stereo
frames at 48 kHz. The speaker amplifier switched off after each run.
The headphone amplifier stayed off. The headset returned to fastboot
with the same boot slot and retry counts.

The [test board](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-audio.dts)
uses the [Qualcomm audio processor](../../../../arch/arm64/boot/dts/qcom/msm8998.dtsi)
and a [C-Media CM7104](../../../../sound/soc/codecs/cm7104.c).
The [sound card](../../../../sound/soc/qcom/monterey.c) sends two channels
of 16-bit audio over primary MI2S. GPIOs 65 and 66 carry the clocks.
Meta’s [RX mask of 2](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-misc.dtsi#L80)
selects data line 1 on GPIO 68. The driver enables GPIO 54 only when
the speaker route is active. The test program chooses the volume.

Three failures are worth checking if playback stops working.

* The sound processor can report that it is running before it answers
  audio requests. On the audio test board, startup now runs automatically
  after USB comes up. The three audio services check the processor's
  [ready bit](../../../../sound/soc/qcom/qdsp6/q6core.c) before asking
  for versions. A timeout makes them wait. B consistently replied with
  state 1, which Meta calls ready for the built-in services. Waiting for
  every module (state 5) left this headset without a sound card.
  On two consecutive RAM boots the card was ready after 3.49 and 3.50
  seconds. Both runs drained 192,000 silent stereo frames and completed
  eight seconds of muted capture with a peak of 1 on both channels.
* The CM7104 identified itself as `0x6327` over I²C. With the supply
  loads from [Meta’s driver](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L2083),
  the power sequence completed. On a fresh boot SPI reported a
  successful upload but the first program word differed. Reading back
  the first word of each block over I²C and retrying a mismatched
  burst once brought up firmware `0xd2201029`, matching the 4.4 headset.
* ALSA timed out waiting for one last frame. The [Q6ASM driver](../../../../sound/soc/qcom/qdsp6/q6asm-dai.c)
  now reports the next frame after a completed period, wrapping at the
  buffer boundary. Four consecutive silent streams drained cleanly.

### Audio RAM test

Use a fresh build directory and the [usual ARM64 tools](README.md).
Set `AUDIO_SYSROOT` to an extracted ARM64 development tree with the
Linux userspace headers, static libc and libm. Set `AUDIO_FIRMWARE` to a
private directory containing `CM710X.bin`, `adsp.mdt` and the matching
`adsp.b00` through `b06`, `b08`, `b09` and `b11` files. Keep the firmware
and image outside Git. QEMU checks USB recovery without these files.

```sh
umask 077
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
export KBUILD_OUTPUT="$PWD/../out/audio"
testdir=tools/testing/overpressure/monterey
mkdir -p "$KBUILD_OUTPUT"
grep -v '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config > "$KBUILD_OUTPUT/fragment"
cat "$testdir/audio.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-sdc-audio.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-audio "$KBUILD_OUTPUT/audio.img"
```

Use the [RAM boot procedure](README.md) on Samsung PVT only.
Leave the headset off your head with headphones unplugged.
At the USB prompt check for `/audio-ready` and run `test-audio jack`.
Check that it reports headphones absent. The sensor and camera boards
still leave audio startup to `load-audio`. Try `test-audio speakers silent` first.
Check for 192,000 drained frames and no audio errors in `dmesg`.
When the listener is ready, run `test-audio speakers tones` and check
for a low tone on the left and a higher tone on the right.

### Microphone and headphones

On Samsung PVT, the muted microphone peaked at 1 on both channels for
eight seconds. With the array enabled and unmuted, the peak reached
5,416 out of 32,768. Both channels gave the same RMS and peak readings
every second. Treat this as a working microphone array. Independent
stereo capture has not been demonstrated. The test muted the mic
again when it finished. In a separate run the muted stream continued
through four seconds of silent playback and after playback stopped.

The listener heard the lower tone on the left and the higher tone on
the right through each socket with one pair of headphones. Linux saw
the left plug, then no plug, then the right plug and finally no plug.
Only the headphone amplifier came on during headphone playback. After
unplugging, four seconds of silent speaker playback enabled only the
speaker amplifier. Both amplifiers were off after every test. The
headset returned to fastboot with unchanged boot slots and retry counts.

The test44 image adds capture on GPIO 67 (primary MI2S data line 0).
The codec gets microphone power from L28. Playback and capture share a
clock, so stopping one stream must leave the other running. The two
[socket detectors](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/msm/msm8998.c#L5057)
use active-low GPIOs 43 and 44. ALSA reports one headphone jack after
150 ms. Either plug blocks the speaker route. The headphone amplifier
uses GPIO 51 and the speakers use GPIO 54.

* **Microphone.** Run `test-audio mic muted`. With the person at the
  headset ready, run `test-audio mic levels`. Stay quiet for two seconds,
  then count aloud. The [test](../../../../tools/testing/overpressure/monterey/test-audio.c)
  prints eight one-second readings of average signal strength (RMS) and
  peak level per channel. It saves no audio. The two channels come from
  the codec’s [mic array](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L1435).
  Channel numbers do not establish physical microphone positions.
* **Headphones.** Insert one plug, run `test-audio jack`, then
  `test-audio headphones silent`. Check that only the headphone amplifier
  comes on and it goes off when playback ends. Keep the headphones off
  your ears for the first `test-audio headphones tones` test. Check the
  two pitches and sides. Unplug, check the jack state, then repeat in
  the other socket.
* **Both streams.** Run `test-audio mic muted &` and start a silent
  playback test while it runs. Check that the full eight seconds
  arrive even after playback stops. Finish with `return-to-fastboot`.

### Remaining audio checks

Only one plug was available. The case where both sockets are occupied
and one plug comes out remains untested. Keep default levels and route
selection in the ALSA profiles and session manager.

## Wear sensor

[Meta disables the direct CM36687 connection](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L65)
and [enables proximity on SyncBoss](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L254).
The [Linux driver](../../../../drivers/iio/imu/oculus-syncboss.c)
reports wear changes and [head movement](#head-rotation) through the Industrial I/O
(IIO) interface. A value of 1 means covered and 0 means clear. The
driver waits for a real reading before reporting either. The decision
to put the headset to sleep belongs to userspace.

On test45 the sensor started clear. Covering it three times produced
exactly three covered and three clear events, in order. On a second
boot, putting the headset on and taking it off produced a single pair
of events 7.9 seconds apart. A muted microphone stream ran for eight
seconds through a driver unload and reload. The hub went into reset,
the microphone kept power, and the sensor came back clear.

The wearer saw the boot logo during that test. The updated RAM image
[clears the boot picture](samsung-display.md#first-picture-on-the-headset)
on startup. Linux verified the black pixels and the wearer confirmed
both lenses were black. The panels remain powered.

### How SyncBoss starts

The [sensor board](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey-pvt-sdc-sensors.dts)
uses [SPI 12](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L1040),
chip select 0, mode 3, at 8 MHz. Horizon on Samsung PVT reported
248-byte transfers. The driver polls every 10 ms for wear alone.
When motion is enabled it requests the same 1 ms interval as Horizon.

The hub runs its existing firmware. This test never loads the flash
programmer or supplies `syncboss.bin`.

* The base board reserves GPIOs 81–84, which blocked SPI 12. Only the
  sensor board releases these pins. Keep GPIOs 0–3 reserved.
* With the unused UART and programming pins pulled down, the hub stayed
  asleep after reset. With [Meta’s idle pin settings](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L951)
  GPIO 119 went high after the driver released reset on GPIO 126.
* The driver checks the header, checksum and packet boundaries before
  accepting a reading. Following [Meta’s sequence](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/mcu/syncboss/syncboss_spi.c#L1381),
  message 3 carries the calibration version (212) and thresholds (205).
  Commands 203 and 204 enable and disable the sensor. Only
  [message 207 with sequence zero](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/mcu/syncboss/syncboss_spi.c#L982)
  supplies the wear state. Other messages include tracking data and
  wake reasons.

### Sensor RAM test

Use the [audio RAM test](#audio-ram-test) setup, including its private
audio firmware. Set `PROX_CAL` to a private directory containing the
target headset’s decimal `PROX_PS_CAL_VERSION`, `PROX_PS_CANC`,
`PROX_PS_THDL` and `PROX_PS_THDH` files. On the test unit Horizon links
these from `/vendor/firmware` to `/persist`. Keep them and the resulting
image private. Never copy calibration between headsets.

For test45 the Android shell could not read the files directly. Its
kernel log showed three matching sets of thresholds and cancellation
values. It omitted the version. We used the [4.4 driver’s initial value
of 1](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/mcu/syncboss/syncboss_spi.c#L126).
The actual version on this unit remains unverified. The Linux driver
requires all four inputs and supplies no defaults.

Use a fresh output directory. After setting the audio build variables,
replace the commands starting at the configuration fragment with these.

```sh
grep -hv '^CONFIG_LOCALVERSION=' arch/arm64/configs/monterey.config "$testdir/audio.config" > "$KBUILD_OUTPUT/fragment"
cat "$testdir/sensors.config" >> "$KBUILD_OUTPUT/fragment"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/fragment" alldefconfig
make -j4 Image.gz modules qcom/msm8998-oculus-monterey-pvt-sdc-sensors.dtb
"$testdir/run.sh" "$KBUILD_OUTPUT" "$busybox"
"$testdir/ramdisk.sh" "$KBUILD_OUTPUT" "$busybox" > "$KBUILD_OUTPUT/monterey.cpio.gz"
"$testdir/boot-image.sh" "$KBUILD_OUTPUT" pvt-sdc-sensors "$KBUILD_OUTPUT/sensors.img"
```

Use a temporary boot on the matching Samsung PVT. Run
`insmod /oculus-syncboss.ko` at the USB prompt. Find the IIO device
whose `name` is `syncboss` under `/sys/bus/iio/devices` and check
`in_proximity_raw`. Run `iio_event_monitor -a syncboss` and cover
the sensor between the lenses for two seconds, then uncover it for
two seconds. Repeat three times. Check for one rising and one falling
event each time. Stop the monitor before unloading the module.
The microphone and hub share L28. Try `load-audio` and
`test-audio mic muted` while watching for changes. Finish with
`return-to-fastboot`.

## Touch controllers

The Quest 1 talks to Touch controllers through the radio in SyncBoss.
Use the headset they already belong to. The driver reads its pairing
list and creates one Linux input device for each recognised hand.
Opening the first device starts the radio beacon. Closing the last
one stops it. The driver has no pairing or firmware update commands.

The [controller protocol notes](https://github.com/nicolas-riera/Quest1-SteamOS/blob/main/docs/controllers-native.md)
describe the LCON messages. In the 4.4 stream, message 0x8f has a
19-byte header followed by four bytes of side information. The first
control or motion record starts at byte 23, counting from zero.
The [decoder](../../../../drivers/iio/imu/oculus-touch.h) uses complete
button, stick, trigger and grip records. It ignores fragments.
Pose tracking is separate.

Each hand supports Linux rumble effects (`FF_RUMBLE`). Touch has one
motor per hand, so the stronger of the two requested levels sets its
strength. The driver sends the level with the usual sensor traffic.
It sends zero when the effect ends, the input closes or the controller
stops sending reports for half a second.

### Test both hands

On a matching Samsung PVT, use the [sensor RAM test](#sensor-ram-test)
and load the SyncBoss module. Run `test-touch` at the USB prompt.
For 15 seconds, tap X twice and Y once on the left, then A twice and
B once on the right. Squeeze each trigger and grip, roll both sticks
in a circle and release everything. The test prints press and release
counts and the range of each axis. Check that the taps match each hand,
that both sticks move through zero and that squeezing increases the
trigger and grip readings. A device name alone only confirms a saved
pairing.

To check vibration, keep both controllers awake and run
`test-touch --rumble left`, then `test-touch --rumble right`. Each
command requests a quarter-second pulse at quarter strength. Only the
selected hand should buzz. The command can confirm that Linux accepted
the request. The radio sends no confirmation that the motor ran.
Finish with `return-to-fastboot`.

### What has been checked

On Samsung PVT B running 4.4, both paired controllers sent roughly
500 reports per second. The decoder accepted 5,959 reports from a
six-second sample at rest with identifying data removed.

During the button test the left controller reported two X taps and one
Y tap. The right reported two A taps, one B tap and one stick click.
Each press had a matching release. Both sticks moved through nearly
their full range and centred again. All four triggers and grips went
from 0 to 4095 and back.

On the same 4.4 headset we sent a short pulse to each controller in
turn. Each controller's accelerometer picked up its own pulse and
settled afterwards.

We replayed the control changes through a simulated SyncBoss in Linux
7.2 under QEMU. The input devices produced the same button counts and
axis ranges as the physical test. A separate simulation checked that
both hands shared one radio start and stop and that held controls
released after half a second of silence. We checked rumble separately
and on both hands together, including stopping after the test program
was killed, retrying a failed stop and dropping the effect when reports
went quiet. The ordinary input test sent no motor commands.

We still need to check the radio, inputs and vibration together on a
physical headset running 7.2 with paired controllers.

## Head rotation

On the Samsung PVT the wearer saw a row of dots stay in place when
looking around. The view tracks turning, nodding and tilting. Leaning
or walking needs the cameras. The test draws the same distant targets
for each eye without lens correction. Yaw can drift over time.

The [driver](../../../../drivers/iio/imu/oculus-syncboss.c) shares one
SPI connection between the wear sensor and a second IIO device named
`syncboss-imu`. The motion buffer starts and stops the accelerometer
and gyroscope together. It leaves wear events running. On this headset
ten successive starts and stops worked. There were no SPI errors or
timeouts during the tests.

### Reading the samples

[Nicolas Riera’s Quest 1 notes](https://github.com/nicolas-riera/Quest1-SteamOS/blob/main/docs/syncboss-imu.md)
describe the enable and disable commands and the units used by Meta’s
library. The RAM test sends the commands directly. On this headset
command 110 with sequence 1 received a zero status in reply 125.
Command 111 stops the stream. Each sample arrived as message 80 with
sequence zero and 36 bytes of little-endian data.

| Offset | Contents |
| --- | --- |
| 0 | Microseconds on the hub clock, unsigned 64-bit |
| 8 | Three single-precision acceleration values in g |
| 20 | Three single-precision angular rates in degrees per second |
| 32 | Four unused bytes in this test |

The buffer contains six signed 32-bit values followed by a 64-bit
timestamp in nanoseconds when all channels are selected. Multiply
each reading by 0.000001 to get m/s² or rad/s. The driver aligns the
newest sample in the first batch with its arrival on the host and
keeps the hub’s sample spacing. That gives elapsed time for rotation.
It does not synchronize the cameras. In a separate timing check,
GPIO 10 rose about 72 times per second while message 224 arrived about
30 times per second. Pairing those events one to one would be wrong.

The [test app](../../../../tools/testing/overpressure/monterey/display/motion-view.c)
maps the sensor axes to right, up and back as `(-Y, -X, -Z)` based on
three hand movements. It measures the gyro offset while still, integrates
the corrected rate into a quaternion and uses gravity to correct tilt.
Only the view uses a short prediction to the middle of the refresh.

### Repeating the test

Build the [sensor RAM image](#sensor-ram-test) with the current
`sensors.config` (test46). With `AUDIO_SYSROOT` set the QEMU check also
runs `test-motion --simulate`. Boot from RAM, load `oculus-syncboss.ko`
and leave the headset still on the desk for `test-motion --still`.
The first half second lets the gyro settle. The next 2.5 seconds
measure the offset. The last four seconds check drift. The offset
stays in RAM and must be measured again after a reboot.

Run `test-motion --view`, put the headset on while seated and look
straight ahead. Once the amber and teal dots appear, look around
gently. The picture should stay in place like marks on a wall. The
test waits for two seconds of continuous wear before starting so
a hand passing over the sensor during pickup does not trigger it.
It clears the picture when the wearer takes the headset off or
the test ends. Finish with `return-to-fastboot`.

### Test46 results

The motion sensor delivered about 994 samples per second. The first
two desk tests each received 6,959 samples in seven seconds with no
gaps longer than 1.5 ms. Corrected rotation drifted 0.04° and 0.05°
over four seconds.

The first view drew 780 times in eleven seconds. The wearer reported
jitter and a scanning effect. The revised test reads both display
counters and draws in the middle rows while the panels scan the outer
rows. It also smooths the edges of the dots. The replay received 11,929
samples in 12 seconds, with a longest interval of 1.007 ms. All 792
updates in the eleven visible seconds finished in their drawing window.
The wearer confirmed both the jitter and the scanning effect were gone.
