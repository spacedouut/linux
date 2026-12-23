# Quest 1 CPU speed

The Quest has two groups of four CPU cores. Cores 0–3 use less power.
Cores 4–7 do the heavier work. Each group shares one clock.

Run `check-speed` at the USB prompt. It works through the cores one at
a time, spending about 20 milliseconds on each. It counts hardware cycles
while the test runs on that core and divides by the time the counter ran.
The result is an average during that short burst. The measurement itself
gives the CPU work to do.

## Current RAM image

The kernel starts both groups at 300 MHz. The [startup script](../../../../tools/testing/overpressure/monterey/start-scaling)
waits for the fan to settle and checks that Linux can limit both groups
for cooling. It gives those checks up to 15 seconds. Once they pass, the
scheduler chooses speeds based on demand. Check for
`Monterey CPU speed follows load` in `dmesg`.

Test9 removes the limits we set for the [first automatic tests](pvt-sdc-cpu-auto.txt).
It leaves the maximum for each group to the chip's factory speed table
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

These were brief checks on USB power. Sustained performance, heat and
battery drain at full speed still need testing.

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
