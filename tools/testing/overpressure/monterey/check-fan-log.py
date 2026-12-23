#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a Quest 1 check-cooling transcript at full, normal and full speed."""
import argparse
import re
import statistics
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    text = args.log.read_text(errors="replace").replace("\r", "")
    pattern = (r"^Sample (\d+), (\d+) RPM, fan setting (\d+)/255\n"
               r"(\d+) sensors, hottest \S+ at -?\d+\.\d C$")
    samples = re.findall(pattern, text, re.MULTILINE)
    if len(samples) != 9:
        sys.exit("Expected three complete samples at each of the three settings")

    speeds = []
    for i, setting in enumerate((255, 120, 255)):
        readings = []
        for expected, sample in enumerate(samples[i * 3:i * 3 + 3], start=1):
            index, rpm, pwm, sensors = map(int, sample)
            if index != expected or pwm != setting or not sensors or not rpm:
                sys.exit(f"Unexpected reading in group {i + 1}, sample {expected}")
            readings.append(rpm)
        speeds.append(statistics.median(readings))

    print(f"Median RPM at 255, 120, 255: {speeds[0]}, {speeds[1]}, {speeds[2]}")
    # The original LPG Lite mismatch gave ~350 RPM even at full command.
    # Use a broad regression check, not a thermal or fan safety limit.
    if min(speeds[0], speeds[2]) <= max(2000, speeds[1]):
        sys.exit("Full speed did not exceed both 2000 RPM and the lower setting")


if __name__ == "__main__":
    main()
