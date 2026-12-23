# Quest 1 CPU speed

The Quest has two groups of four CPU cores. Cores 0–3 use less power.
Cores 4–7 do the heavier work. Each group shares one clock.

Run `check-speed` at the USB prompt. It works through the cores one at
a time, spending about 20 milliseconds on each. It counts hardware cycles
while the test runs on that core and divides by the time the counter ran.
The result is an average during that short burst. The measurement itself
gives the CPU work to do.

## Current RAM image

Starting with test11, the [kernel configuration](../../../../arch/arm64/configs/monterey.config)
selects `schedutil` by default. Linux chooses a speed for each group as
soon as its driver starts. Both groups can speed up while the fan is
still running at its full startup speed. Earlier images waited for a
script to check cooling and switch both groups out of low-power mode.

On [two test11 RAM boots](pvt-sdc-kernel-cooling.txt) both groups were
already using `schedutil` within 3.4 seconds. Linux reported separate
cooling controls for the two groups. The minimum was 300 MHz on both.
Short measurements reached 1,901 MHz on CPU3 and 2,208 MHz on CPU5.

Test9 removed the limits we set for the [first automatic tests](pvt-sdc-cpu-auto.txt).
It left the maximum for each group to the chip's factory speed table
and any active cooling request. The CPU can still slow down at idle.

| Cores | Lowest speed | Old test8 limit | Test9 maximum on this unit |
|---|---:|---:|---:|
| 0–3 | 300 MHz | 960 MHz | 1,900.8 MHz |
| 4–7 | 300 MHz | 979.2 MHz | 2,208 MHz |

On [four test9 RAM boots](pvt-sdc-cpu-full.txt) the limits matched the
hardware maximums. With automatic scaling, short samples reached 1,901 MHz
on CPU3 and 2,187 MHz on CPU7. To check the top speeds directly, we briefly
raised each group's minimum to its maximum, one group at a time. All three
20 ms samples on CPU3 rounded to 1,901 MHz and all three on CPU7 measured
2,208 MHz. We restored both minimums to 300 MHz and returned to fastboot.

## CPU stress test

All eight cores held full speed for three minutes on two test10 RAM
boots. We used the Samsung PVT headset with USB connected and the
screens off. Both runs finished without a calculation error.

The USB recording on the first run missed some temperature readings.
We repeated the test and saved a [complete recording](pvt-sdc-cpu-stress.txt).
The smaller cores averaged 1,900.6 MHz and the larger ones averaged
2,208.0 MHz on both runs. We saw no thermal throttling.

On the repeat, each core spent at least 179.75 of the 180 seconds
doing work. Together they checked 10,027,393 blocks of calculations.
The hottest reading rose from 37.0 °C at idle to 63.1 °C on CPU7.
After 30 seconds of cooldown the hottest reading was 38.1 °C.
The fan stayed on its lower setting and averaged 2,105 RPM under load.

The battery warmed from 29.1 to 29.4 °C. It supplied an average of
462 mA under load even with USB plugged in. Current flowed back into
the battery during cooldown. This measures the battery's share of the
power draw. The [four-minute GPU test](gpu.md#gpu-and-screen-stress-test)
ran with both screens on and the CPU cores free for normal work.
In the [combined test](gpu.md#combined-cpu-and-gpu-test) the fast cores
slowed from 2.21 to 1.83 GHz, then reached 2.21 GHz again after cooldown.

Both boots returned to fastboot with the same boot slot and retry counts.

### Running the test

Run `check-cooling` at the USB prompt. Once the fan has settled near
2,100 RPM and the headset is cool, run `stress-cpu`. Keep the headset
off your face with the vents clear. Allow about four minutes.

The [test](../../../../tools/testing/overpressure/monterey/stress-cpu) records
five seconds at idle, loads cores 0 and 4 for 15 seconds, runs all eight
cores for three minutes and watches the next 30 seconds of cooldown.
It leaves the speed, fan and temperature settings alone.

Each [worker](../../../../tools/testing/overpressure/monterey/check-speed.c)
checks four integer calculations every 65,536 iterations. It counts
cycles and active time in one-second intervals. A worker stops on a
wrong result, loss of its parent process or expiry of its own timer.
The headset also checks temperatures, battery voltage and RPM about
once a second. The test stops at 82 °C on a chip sensor, 40 °C on the
battery, below 3.5 V or below 1,000 RPM. These are test cutoffs.
The CPU slowdown threshold remains 75 °C.

To check a saved log, keep the lines starting with `SAMPLE` or `LOAD`
and the final `Monterey CPU stress passed` line. The checker looks for
missing samples, out-of-range readings and incomplete work. It requires
at least 171 active seconds on every core during the three-minute run.

```sh
tools/testing/overpressure/monterey/check-stress-log.py \
    Documentation/arm64/qcom/monterey/pvt-sdc-cpu-stress.txt
```

## Checking heat limits

We tested one core from each group by lowering its slowdown threshold
to about 4 °C below the current reading. We restored it to 75 °C after
each test. We left the emergency shutdown settings alone.

In the [test7 checks](pvt-sdc-cpu-steps.txt) the smaller cores stayed limited to 364.8 MHz after the threshold
went back up. Linux's step-wise cooling policy looks for a falling reading
to release the limit. Moving the threshold above a steady temperature can
stop the frequent temperature checks before that happens.

Test8 keeps checking each CPU once a second outside the slowdown range.
[The test log](pvt-sdc-cpu-auto.txt) shows the cooling requests clearing
on both groups. The larger cores measured 300 MHz under the test limit
and 979 MHz after it cleared. The other group could still run at 960 MHz.
On the smaller cores, both repeats cleared the cooling request within
three seconds. Those requests were small enough that the 960 MHz ceiling
remained the tighter limit during both repeats.

## Starting point

On [test6](pvt-sdc-cpu-baseline.txt) the smaller cores ran at 1,555 MHz
while the bigger ones stayed at 300 MHz. Three passes gave the same
results on every core. Linux had no way to change the speeds in that build.

The original 4.4 headset uses the `msm` driver and `interactive` policy.
Its reported range is 300–1,900.8 MHz on the smaller cores and 300–2,304 MHz
on the bigger ones. The highest rate there includes single-core boost.
The reference headset and test headset may have different factory limits.

## How the port works

The clock hardware on this chip needs a table pairing each speed with
a voltage level. Linux reads the factory calibration for this particular
chip. The [voltage driver](../../../../drivers/pmdomain/qcom/cprh.c)
works out the voltages and the [speed driver](../../../../drivers/cpufreq/qcom-cpufreq-osm.c)
programs the hardware. The [board check](../../../../tools/testing/overpressure/monterey/check-board.py)
compares the speed and level pairs against the four chip variants in the
[4.4 hardware description](live-fdt.dts). We leave out single-core boost.

This tree uses the CPU parts of the [December 2026 Qualcomm patch series](https://lore.kernel.org/all/20261219-cpr3-gfx-v16-0-34de6f321794@oss.qualcomm.com/).
The selected patches are 11, 15, 18–28, 30, 32, 46, 47, 49 and 63–65.
We adjusted the allocation and power domain calls for this 7.2 tree.
The [separate power management fix](https://lore.kernel.org/all/20261019-fix-qcom-saw-v1-2-9c7ba3fc2493@oss.qualcomm.com/)
preserves the firmware settings when the hardware has no sequence memory.

The [thermal settings](../../../../arch/arm64/boot/dts/qcom/msm8998.dtsi)
let each core request a lower speed for its group at 75 °C. This works
alongside the [automatic fan](fan.md). A temperature limit in the board
description alone cannot prove that throttling works under load.
