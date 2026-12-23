# Quest 1 radios, sound and controls

Start with **the volume buttons**. We can test them before we have sound
or any more firmware. Then bring up Bluetooth and Wi-Fi one at a time.
For the wear sensor we need a way to talk to the headset’s sensor controller.
For sound we need both Qualcomm’s audio processor and the C-Media chip.

This is a plan for the Samsung [PVT](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-pvt-sdc.dts#L16) (0x0e).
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

Both use the **WCN3990**. Linux already has drivers for each half. The first
job is to get the shared power supplies and firmware right.

Meta [warns that moving the modem memory breaks both](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1-reserved-memory.dtsi#L41).
[Monterey already reserves](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi#L256)
48 MiB at `0x8cc00000`. Keep it there. Check the separate 1 MiB WLAN shared
area and the modem image size before starting the radio firmware.

Compare [Meta’s power wiring](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm/boot/dts/qcom/msm8998-mtp.dtsi#L16)
with the [7.2 example](../../../../arch/arm64/boot/dts/qcom/msm8998-mtp.dts#L35).
Both radios use L7, L17 and L25 and the RF clock. Wi-Fi also uses L5.
Meta’s [Bluetooth power driver](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/bluetooth/bluetooth-power.c#L562)
requests power from S3, S5 and the BOB regulator’s first control pin.
The 7.2 example uses S4 for I/O. Check how those connections and voltages
map to the Quest before enabling either radio.
Test that turning one off leaves the other working.

### Bluetooth

Bluetooth talks over a serial port. Use `blsp1_uart3` at `0xc171000`
with flow control on GPIOs 45–48.
[UART2 belongs to SyncBoss](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/arch/arm64/boot/dts/oculus/vs1.dtsi#L1086). Add the
`qcom,wcn3990-bt` child and enable networking, Bluetooth, serial device
support (`SERIAL_DEV_BUS`) and `BT_HCIUART_QCA`. The [Qualcomm driver](../../../../drivers/bluetooth/btqca.c#L818)
selects `qca/crbtfw*.tlv` and `qca/crnv*.bin` by controller version.

First check that Linux reads the controller version and a valid, stable
address. Then use BlueZ to pair a known accessory and reconnect after a
power cycle. That tests ordinary Bluetooth. Touch tracking is separate.

### Wi-Fi

Wi-Fi talks to firmware running on a separate processor inside the Snapdragon.
We need that processor to answer before Linux can find a network.

The [4.4 tree](live-fdt.dts#L4294) disables its ath10k node. Meta uses
[ICNSS](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/soc/qcom/icnss.c#L1502) and the
[Oculus WLAN profile](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/staging/qcacld-3.0/configs/default.oculus_defconfig#L19).
On 7.2 use [the integrated Wi-Fi node](../../../../arch/arm64/boot/dts/qcom/msm8998.dtsi#L4283)
and `ATH10K_SNOC`.

1. Bring up the [modem processor](../../../../drivers/remoteproc/qcom_q6v5_mss.c#L2376)
   with `QCOM_Q6V5_MSS`, SMP2P, GLINK over shared memory and QRTR.
   Check for `mba.mbn`, `modem.mdt` and the WLAN firmware service.
   If that service never appears, fix processor startup and messaging first.
2. Check the [chip and board IDs](../../../../drivers/net/wireless/ath/ath10k/qmi.c#L862)
   and firmware requests. Linux looks in `ath10k/WCN3990/hw1.0/` for
   matching `board-2.bin` data or `board.bin` and a supported
   [firmware-N.bin](../../../../drivers/net/wireless/ath/ath10k/core.c#L2205).
   Verify the board data matches the Quest antennas before transmitting.
3. Check that the interface appears, then use NetworkManager to join a
   known network, get an address and transfer data. Repeat with Bluetooth
   active and check for disconnects or memory faults.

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
