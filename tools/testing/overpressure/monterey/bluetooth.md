# Headless WCN3990 RAM test

Use the build environment and matching 4.4 reference DTBs from [README.md](README.md).
Both variants keep the panel reset hog and leave UFS disabled. The Bluetooth-only
tree leaves the modem and Wi-Fi off. For coexistence set `radio=wifi-bluetooth`
and provide the same unit's WLAN and modem inputs described in the Wi-Fi test.
Confirm the WLAN board ID and calibration independently on each unit.

```bash
radio=bluetooth
cfg=arch/arm64/configs
inputs=("$cfg/monterey.config" "$cfg/monterey-bluetooth.config")
if [[ $radio == wifi-bluetooth ]]; then inputs+=("$cfg/monterey-wifi.config"); fi
awk '!seen[$0]++' "${inputs[@]}" > "$KBUILD_OUTPUT/$radio.inputs"
make KCONFIG_ALLCONFIG="$KBUILD_OUTPUT/$radio.inputs" alldefconfig
make -j4 Image.gz qcom/msm8998-oculus-monterey-pvt{,-b}-sdc-"$radio".dtb
for variant in pvt-sdc pvt-b-sdc; do
    target=msm8998-oculus-monterey-$variant-$radio
    tools/testing/overpressure/monterey/check-board.py "--$radio" \
        "$KBUILD_OUTPUT/vs1-$variant.dtb" \
        "$KBUILD_OUTPUT/arch/arm64/boot/dts/qcom/$target.dtb"
done
```

Check that SERIAL_DEV_CTRL_TTYPORT, BT_HCIUART_SERDEV, BT_HCIUART_H4, BT_QCA,
FW_LOADER, BT_BREDR and BT_LE resolved to y. Keep the console off ttyMSM1.
Serdev owns UART3. Exclude the legacy btattach and bt_power service.

## Evidence and limits

Meta 6929f734ce0e, under arch/arm64/boot/dts, routes both Samsung PVT boards
through oculus/vs1-dvt.dtsi and qcom/msm8998-mtp.dtsi. The latter enables
BLSP1 UART3 and specifies the rail and RF_CLK2_PIN votes for bluetooth-power.c.
Use the PM8998 S4 I/O mapping from Linux msm8998-mtp.dts. L7, L17 and L25
share their supply nodes with WLAN. L25 uses Meta's Bluetooth 3.312 V vote.
S5 and S3 feed L7 and L17. Bulk enable does not reproduce Meta's individual
S5 and BOB pin1 votes or ordering. Check cold-start rail and RF clock state.
Do not infer a chip reset from rail cycling while WLAN holds supplies.

Quest1-SteamOS bc10346afe36, docs/bluetooth.md and kernel/bt-wcn3990.patch,
reports the reset before version read, 3 Mbit/s switch with flow control kept
on, missing speed event and unacknowledged mode-3 patch. Drain each segment,
allow 300 ms before NVM and 200 ms after reset. Disable IBS and deep sleep
in the NVM copy because the next reset stalled with them enabled. This costs
idle power. Suspend and RX wake are unverified. Keep the unit stationary,
off-face and awake during this test.

## Hardware gates

1. Before probe, put the unit's own `qca/crbtfw21.tlv` and `qca/crnv21.bin`
   under /lib/firmware in a private RAM image. Supply `local-bd-address` on
   /soc@0/serial@c171000/bluetooth in the private boot DTB using the same
   unit's six native-order bytes after the 01 01 06 header in persist
   bluetooth/.bt_nv.bin. Never commit the address, image or captures.
2. With an authorized recovery path, verify the board ID, headless reset
   and storage state. Require SoC 0x40010214, ROM 0x0201, both firmware
   loads and the QCA setup completion log. Check the reported public address
   locally against persist before discovery. Stop on an unconfigured adapter,
   lost events, unexpected resets, voltage errors or rising temperature.
3. With no other discovery client, run `btmgmt --index 0 power on` and
   `btmgmt --index 0 info`. Check BR/EDR and LE. Run `btmgmt --index 0 find -l`
   and `btmgmt --index 0 find -b` separately with known nearby peers.
   Verify scan termination and Inquiry Complete in a private btmon trace.
   Repeat after idle, power off/on and a warm restart. On the combined tree,
   repeat during WLAN traffic and check that toggling Bluetooth leaves WLAN
   connected. Record timeouts by stage and keep identifiers out of reports.
