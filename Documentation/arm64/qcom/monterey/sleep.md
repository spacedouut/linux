# Suspend and wake

The RAM image can suspend to idle. Running programs pause and memory
stays powered. The PM8998 power button already supports wake by default.
The PM8998 real-time clock (RTC) provides a backup alarm. The fan stops
during suspend and starts again on resume.

From the idle USB shell run one test at a time. Leave the cable connected.
The serial port can disappear and come back, so save the result in RAM.

```sh
setsid test-suspend timer 10 </dev/null >/wake.log 2>&1 &
```

After the headset wakes, reconnect if needed and run `cat /wake.log`.
For a button test replace `timer 10` with `key 25` and tap Power once
after the headset falls asleep. The timer still wakes it if the tap fails.

The test uses `freeze` without changing the default sleep mode. It refuses
to replace a pending alarm. It checks both the kernel's suspend count and
the interrupt that woke the headset. A timer wake cannot pass the button
test. Run `check-cooling` after waking to check the fan and temperatures.

This tests the kernel's suspend-to-idle path. The installed 4.4 system
also has [a sleep service](https://github.com/nicolas-riera/Quest1-SteamOS/blob/56affaac41bd994e49b6fcfe2ac7040d9fc2b5c0/docs/sleep.md)
that manages the display, tracking, wireless devices and SteamVR. A
successful wake here says nothing about restoring a running VR session
or reaching the platform's deepest sleep state.

## Samsung PVT result

Two timed RAM boots entered suspend to idle. A ten-second alarm brought
the headset back in eleven seconds each time. The second run recorded
one RTC interrupt and no button interrupts. The fan started at 3,958 RPM
and settled at 2,170 RPM. Both panels stayed disabled, and the display
configuration check passed again after resume.

With the camera driver loaded, the four cameras delivered 117 matched
sets before suspend and 116 after the timer woke the headset. Both
two-second runs matched the SyncBoss pulses with no unmatched frames.
A separate button test woke after eight seconds, well ahead of the
40-second backup alarm. Linux recorded one Power interrupt and no RTC
interrupts.
