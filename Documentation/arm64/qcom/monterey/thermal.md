# Quest 1 thermal protection

The power chips can shut down on their own if they overheat. Linux also
controls the fan and responds to processor temperatures. A power chip's
built-in shutdown cannot tell us whether the processor or battery is safe.

## What Meta shipped

The [4.4 configuration](vendor-4.4.config) and [live device tree](live-fdt.dts)
come from the Samsung PVT B headset. The driver links below point to the
matching Quest 1 source release.

* **Power chips.** The [PMIC temperature driver](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/thermal/qpnp-temp-alarm.c#L519)
  clears software overrides of hardware shutdown stages 2 and 3. It also
  clears overrides at suspend. The captured tree does not request
  `qcom,allow-override`.
* **Processor.** The 4.4 tree sets a 70 °C core limit, a 105 °C threshold
  for taking cores offline and a 115 °C reset threshold. The
  [thermal monitor](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/thermal/msm_thermal.c#L2876)
  reads the sensors and can ask secure firmware for a reset. That path
  depends on the monitor and a firmware check. We have no evidence that
  the processor resets independently at 115 °C.
* **Fan.** `CONFIG_VS1_BOARD=y` builds the [Quest fan driver](https://github.com/facebookincubator/oculus-linux-kernel/blob/6929f734ce0e602018790ff3a52dc7bad646af60/drivers/platform/oculus/vs1-board.c#L378).
  It polls five chip sensors and the battery. The board requests full
  speed at 85 °C on a chip or 48 °C on the battery. It stops the fan
  on display power-down and during suspend, then restores power on resume.
* **Charging.** The SMB2 table lists 3, 2.5, 1.5 and 0.5 A current limits.
  The tree alone does not show which limits a running system selects.

## What Linux 7.2 does

[CPU cooling](../../../../arch/arm64/boot/dts/qcom/msm8998.dtsi) starts at
75 °C with a critical trip at 110 °C. The [GPU test](gpu.md) also enables
clock cooling at 75 °C. The [PM8998](../../../../arch/arm64/boot/dts/qcom/pm8998.dtsi)
has separate 105 °C passive and 125 °C critical trips for its own die.

The [fan](fan.md#automatic-control) uses the same six inputs and full-speed
thresholds as 4.4. We keep cooling active when the screens are dark because
Linux can still run the cameras and GPU. The [driver](../../../../drivers/hwmon/pwm-fan.c)
stops the fan during system suspend and requests full speed on resume
until it has fresh feedback. The battery fan trip does not limit charger
current. The standard RAM image leaves charging to firmware.

These are settings and code paths. We did not heat a headset to a shutdown
threshold or deliberately stop a running fan.
