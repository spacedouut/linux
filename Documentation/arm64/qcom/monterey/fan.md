# Quest 1 fan and temperature checks

Linux controls the fan from boot. Run `check-cooling` in the USB shell to
see the fan setting, measured speed and hottest sensor. Cooling continues
when the shell is closed. Another distribution can use the same kernel
and board description without installing a fan service.

## Automatic control

On [two test11 RAM boots](pvt-sdc-kernel-cooling.txt), the Samsung PVT
headset started at full speed and settled near 2,100 RPM. We checked how
it handled heat by changing only the temperature that requests full fan
speed. The CPU slowdown and emergency shutdown settings stayed in place.

* We lowered the memory threshold from 85 °C to 29.6 °C. The fan went
  from 2,050 to 3,900 RPM. After restoring 85 °C, the sensor stayed at
  33.6 °C for nine seconds and the fan stayed fast. Linux's default
  cooling policy looks for a falling temperature to reduce its request.
  Changing a threshold alone can leave a request in place.
* We set the CPU4 fan threshold to 35.9 °C and gave that core four seconds
  of work. It reached 41.4 °C. The fan reached 3,929 RPM. We left the
  threshold alone while the CPU cooled. The fan went back to 2,080 RPM,
  then we restored 85 °C and checked all six settings.

The [board description](../../../../arch/arm64/boot/dts/qcom/msm8998-oculus-monterey.dtsi)
connects six sensors to the fan. Each can request full speed. The
temperatures and running speeds come from the [4.4 hardware description](live-fdt.dts).
The old driver stopped the fan when the screens were off. We keep it
running while Linux is awake.

| 4.4 sensor | Linux 7.2 temperature name | Full speed at | Can slow down at |
|---|---|---:|---:|
| 1 | `cpu0-thermal` | 85 °C | 84 °C |
| 7 | `cpu4-thermal` | 85 °C | 84 °C |
| 12 | `gpu-bottom-thermal` | 85 °C | 84 °C |
| 13 | `gpu-top-thermal` | 85 °C | 84 °C |
| 21 | `mem-thermal` | 85 °C | 84 °C |
| battery | `battery-thermal` | 48 °C | 46 °C |

Match the old client IDs to the sensor IDs on each controller. The first
four use the same numbers on the first controller. Client 21 is input 2
on the second controller. The [battery](README.md#battery-monitor)
temperature uses the same units as the other five in the thermal interface.

The [fan driver](../../../../drivers/hwmon/pwm-fan.c) checks feedback
about once a second. Any high reading, missing or invalid sensor, duplicate
zone name or speed below 1,000 RPM requests full speed (255). We chose
1,000 RPM to catch the earlier 350 RPM fault. At startup and after a fault,
the fan needs five good samples with all six temperatures at or below
the lower limits. It can slow to 120 when Linux has also released its
full-speed request. The gap between the two limits prevents rapid switching.
The speed and enable controls in the hardware monitor are read-only here.

The [QEMU test](../../../../tools/testing/overpressure/monterey/run-fan.sh)
uses the same kernel with a virtual fan. It checks the actual speed command
and feeds the driver pulses to measure. It covers both kinds of temperature
limit, two hot sensors, a stopped rotor, low RPM, failed and invalid readings,
sensor removal and recovery. It never runs on the Quest.

The [test5 recordings](pvt-sdc-auto-fan.txt) document the earlier shell
controller and its restart test. Test11 removes that controller.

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
uses Linux’s `pwm-fan` driver with feedback protection enabled. The fan starts at full speed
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
The two manual builds shared the `test3` version string. Use the image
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

The [three-minute CPU test](cpu-speed.md#cpu-stress-test) used test10
and peaked at 63.1 °C. Test11 has switched speeds on hardware at a lowered
threshold. We have yet to test sustained high heat or a physical fan fault.
Full power cannot fix a stuck rotor. Check cooling with graphics and both
screens running, shutdown, sleep and resume before long sessions.
