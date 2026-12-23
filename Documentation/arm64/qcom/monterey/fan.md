# Quest 1 fan and temperature checks

The second headset ran Linux 7.2 from RAM and changed fan speed on command.
Both tests started in fastboot, ran at idle and returned to fastboot. Neither
test changed a boot slot. The Samsung PVT B headset stayed on its 4.4 kernel.

| Test on Samsung PVT | Full speed | Lower setting | Full speed again |
|---|---:|---:|---:|
| [First run](pvt-sdc-fan-fixed.txt) | 3,870 RPM | 2,080 RPM | 3,900 RPM |
| [Repeat](pvt-sdc-fan-repeat.txt) | 3,900 RPM | 2,111 RPM | 3,925 RPM |

Each number is the median of three readings taken two seconds apart.
The hottest reading across 20 sensors reached 35.7 °C during these short
checks. We have no readings under sustained load yet.

## What works

The [board description](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi)
uses the standard Linux `pwm-fan` driver. The fan starts at full speed
(255). The old kernel's normal setting is 120. Linux counts two falling
edges on GPIO 26 per revolution. The speed control signal uses PMI8998
GPIO 8, function 1, with a requested period of 40 microseconds. The old
driver calls the controller at 0xb600 PWM 6. Linux counts from zero,
so it uses channel 5. PM8998 L19 supplies 3.104 V.

On the first build, a full-speed request produced only 351–381 RPM.
The lower setting produced a zero reading. The Qualcomm driver calculated
the command on a 0–63 scale while the LPG Lite controller used 0–511.
The old readback code checked the wrong bit, so Linux reported full duty.
Using bit 4 for the resolution on both writes and reads changed register
0xb641 from 0x13 to 0x03. The tests above used that fix.

## Repeat the checks

Run `check-cooling` in the USB shell. It reads the fan setting, measured
RPM and hottest sensor three times. It leaves the fan speed alone.
The two temporary builds shared the `test3` version string. Use the image
checksum recorded in the logs to identify the tested build.

To replay the saved checks from the kernel root, run the following.

```sh
for log in Documentation/arm64/qcom/monterey/pvt-sdc-fan-*.txt; do
    tools/testing/overpressure/monterey/check-fan-log.py "$log"
done
```

The checker expects three groups from `check-cooling` at 255, 120 and 255.
It rejects missing or stopped readings and checks that both full-speed
medians exceed the lower setting and 2,000 RPM. This catches the original
failure on this headset. It does not establish a safe operating temperature.

## Still to test

There is no automatic temperature-based speed adjustment in this build.
The old system used processor and battery readings. The [battery zone](README.md#battery-monitor)
is available in test4. Verify the processor sensor mapping before enabling
a fan curve. We also need to check overheating protection, fan failure,
sleep and resume before long sessions.
