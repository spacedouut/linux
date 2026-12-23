# Quest 1 radios, sound and controls

The [radio test](#radio-results) reached a Wi-Fi router while Bluetooth was scanning.
The volume buttons can be tested independently of sound.
For the wear sensor we need a way to talk to the headset’s sensor controller.
For sound we need both Qualcomm’s audio processor and the C-Media chip.

These notes cover the Samsung [PVT](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-pvt-sdc.dts#L16) (0x0e).
The [4.4 capture](live-fdt.dts) came from a [PVT B](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-pvt-b-sdc.dts#L16)
(0x0c). Both inherit [Meta’s DVT changes](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L14).
The 4.4 driver bindings confirm which drivers attached on PVT B. The
7.2 results below apply to Samsung PVT only.

## What to collect

Use the working 4.4 system or a local firmware backup. Start with a read-only
inventory of firmware names, symlink targets and boot messages. Keep device
files, addresses and calibration private. The RAM image can carry test
copies of the required firmware while internal storage stays disabled.

| For | Look for |
| --- | --- |
| Radios | The running firmware build, modem loader and image, WLAN chip and board IDs, matching board data, Bluetooth ROM version and patch names |
| Sound | `adsp.mdt` and its segments, `CM710X.bin` with this capitalization, ALSA card name, mixer settings and audio profiles for speakers, headphones and capture |
| Wear sensor | The four `PROX_PS_*` files below from the **target headset itself**. The reference can tell us where to look. |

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
  taps gave exactly three presses and three releases. Idle power use and
  Touch controllers still need separate tests.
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

One [C-Media CM710x chip](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L86) serves all three. PVT B changes
the ALSA card name to include `pvt_revB`. Check the name before reusing
audio profiles. Two pieces can be tested separately.

1. **Start Qualcomm’s audio processor.** Enable sound, ASoC and
   [QCOM_Q6V5_PAS](../../../../drivers/remoteproc/qcom_q6v5_pas.c#L1013) for the
   [ADSP](../../../../arch/arm64/boot/dts/qcom/msm8998.dtsi#L4051). Check that
   `adsp.mdt` starts and the audio services answer over GLINK and APR.
   Linux has [QDSP6 support](../../../../sound/soc/qcom/Kconfig#L137). We still
   need to describe its services, audio ports and the Quest sound card.
2. **Start the CM710x with both amplifiers off.** Enable QUP I²C and SPI.
   Use [I²C bus 8](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L835) (`blsp2_i2c2`, address `0x2c`)
   for register access. Check the 19.2 MHz clock, L15 and L18 supplies,
   package select GPIO 42, regulator enable 53 and reset 64.
   [The production boards](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L80) override the original
   firmware path. They load [CM710X.bin](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L972)
   over [SPI 5](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L213) (`blsp1_spi5`, CS0, mode 3,
   up to 20 MHz). The MAX98927 node is disabled.

There is no CM710x driver in this 7.2 tree. Compare [Meta’s SPI commands](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x-spi.c#L23)
with [RT5677 SPI](../../../../sound/soc/codecs/rt5677-spi.c#L34) before writing
a new transport. Both use 240-byte bursts and the same write opcodes.
[Meta’s default register table](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L291) also
contains the [RT5677 ID](../../../../sound/soc/codecs/rt5677.c#L37) `0x6327`.
That is a clue for code reuse. Confirm the actual chip ID and account for
C-Media’s firmware format and mixer controls before choosing a driver.

Connect the two chips over [primary MI2S](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/msm/msm8998.c#L8105).
GPIOs 65 and 66 carry the clocks. Meta’s [RX 2 and TX 1](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-misc.dtsi#L80)
are bit masks. The [7.2 binding uses line numbers](../../../../sound/soc/qcom/qdsp6/q6afe-dai.c#L1050).
Use line 1 (GPIO 68) for playback and line 0 (GPIO 67) for capture.
Start with [48 kHz, two channels, 16-bit samples](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L1983)
in both directions.

* **Speakers.** Keep [amplifier power](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L1572)
  tied to the active audio route and successful firmware load. Start muted.
  Test quiet left and right tones off-head with speaker enable GPIO 54.
  Check for silence at idle and clean playback after closing and reopening.
* **Headphones.** Detect [both sockets](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/msm/msm8998.c#L5057)
  on active-low GPIOs 43 and 44 with 150 ms debounce. Either plugged in
  means headphones present. Test each, both, then unplug one at a time.
  Verify headphone enable GPIO 51 and that the speakers stay muted until
  the last plug comes out. Report jack state through ALSA.
* **Microphone.** Check the L28 supply, capture gain, mute and
  [Mic Array Switch](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/sound/soc/codecs/cm710x.c#L1435). With the wearer
  present and ready, check live levels on both channels, then simultaneous
  playback and capture. Verify what each channel contains before labeling it.
  Put default levels and route selection in the ALSA profiles and session manager.

## Wear sensor

[Meta disables the direct CM36687 connection](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L65)
and [enables proximity on SyncBoss](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-dvt.dtsi#L254).
Linux 7.2 needs a driver to talk to that controller. It also handles motion
data, so we can reuse the communication code for tracking.

1. Bring up [SPI 12](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L1040) (`blsp2_spi6`, CS0, mode 3,
   up to 8 MHz), reset GPIO 126, time sync 10 and wake 119. L28 also feeds
   the microphone. Keep both consumers on the same regulator. Use the
   firmware already on the controller. `syncboss.bin` belongs to the flash
   programmer and can stay out of the test image.
2. Check packet lengths, headers and checksums. Load the target’s
   [calibration](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/mcu/syncboss/syncboss_spi.c#L241)
   from `PROX_PS_CAL_VERSION`, `PROX_PS_CANC`, `PROX_PS_THDL` and
   `PROX_PS_THDH`. Follow [Meta’s sequence](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/mcu/syncboss/syncboss_spi.c#L1381).
   Send version and thresholds as subtypes 212 and 205 of message 3,
   then enable with 203. Disable with 204.
3. Watch for [message 207](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/mcu/syncboss/syncboss_spi.c#L982)
   with sequence zero. Its first data byte reports covered or clear.
   [System up and down](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/oculus/include/uapi/linux/syncboss.h#L55)
   are separate events. With the displays off, cover and uncover several
   times, then retry while toggling microphone capture. Check for one
   transition each way. Expose proximity through Linux’s sensor interface
   and leave the decision to blank the screens to userspace.
