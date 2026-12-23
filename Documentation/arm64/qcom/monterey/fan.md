# Quest 1 fan and temperature checks

The RAM image now adjusts the fan once a second, even with the screens
off and the USB shell disconnected. Run `check-cooling` to see the speed
and hottest sensor. Run `dmesg | grep "Monterey fan"` for the reasons
behind speed changes.

## Automatic control

On the [first test5 boot](pvt-sdc-auto-fan.txt) the fan started at
3,870 RPM and settled near 2,080 RPM. On the second boot we stopped
the control process. Its supervisor immediately requested full speed.
The fan reached 3,900 RPM and settled at 2,082 RPM after the restart.
Both tests ran at idle with USB power and returned to fastboot.

The [controller](../../../../tools/testing/overpressure/monterey/fan-control)
runs in the temporary filesystem. It uses the six sensors and two running
speeds from the [4.4 hardware description](live-fdt.dts). The old driver
stopped the fan with the screens off. Our screens stay dark throughout
these tests, so we keep the fan running.

| 4.4 sensor | Linux 7.2 temperature name | Full speed at | Can slow down at |
|---|---|---:|---:|
| 1 | `cpu0-thermal` | 85 °C | 84 °C |
| 7 | `cpu4-thermal` | 85 °C | 84 °C |
| 12 | `gpu-bottom-thermal` | 85 °C | 84 °C |
| 13 | `gpu-top-thermal` | 85 °C | 84 °C |
| 21 | `mem-thermal` | 85 °C | 84 °C |
| battery | `pmi8998-bms` | 48 °C | 46 °C |

Match the old client IDs to the sensor IDs on each controller. The first
four use the same numbers on the first controller. Client 21 is input 2
on the second controller. The [battery](README.md#battery-monitor)
temperature uses the same units as the other five in the thermal interface.

Any one high reading requests 255. Missing, invalid or duplicate readings
and speeds under 1,000 RPM also request 255. We chose that cutoff to catch
the earlier 350 RPM fault. At startup and after any of these triggers,
all six readings must stay at or below the lower limits with good RPM
for five samples before the fan drops to 120. The gap between limits
keeps the fan from changing speed repeatedly near a threshold.

The [emulator test](../../../../tools/testing/overpressure/monterey/test-fan)
checks 119 samples and a controller restart using files in RAM. It covers
each temperature boundary, bad sensor data, a missing or repeated sensor,
low RPM, a stopped fan and recovery. No headset was deliberately heated.

## Earlier manual tests

The second headset ran Linux 7.2 from RAM and changed fan speed on command.
Both tests started in fastboot, ran at idle and returned to fastboot. Neither
test changed a boot slot. The Samsung PVT B headset stayed on its 4.4 kernel.

| Test on Samsung PVT | Full speed | Lower setting | Full speed again |
|---|---:|---:|---:|
| [First run](pvt-sdc-fan-fixed.txt) | 3,870 RPM | 2,080 RPM | 3,900 RPM |
| [Repeat](pvt-sdc-fan-repeat.txt) | 3,900 RPM | 2,111 RPM | 3,925 RPM |

Each number is the median of three readings taken two seconds apart.
The hottest reading across 20 sensors reached 35.7 °C during these short
checks. The [longer CPU test](cpu-speed.md#cpu-stress-test) uses the
automatic controller.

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

The [three-minute CPU test](cpu-speed.md#cpu-stress-test) peaked at
63.1 °C. The fan stayed on its lower setting throughout. We have only
tested the switch to full speed under high heat with simulated readings.
We also simulated a stopped fan. Full power cannot fix a physically
stuck fan. Check cooling with graphics and both screens running, shutdown,
sleep and resume before long sessions. A permanent system will also
need to start the controller or provide equivalent cooling.
