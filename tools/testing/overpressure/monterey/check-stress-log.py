#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify a complete stress-cpu transcript and summarize the eight-core run."""
import argparse
import sys
from pathlib import Path
from statistics import mean
from typing import NamedTuple


class Sample(NamedTuple):
    uptime: float
    hottest: int
    battery: int
    rpm: int
    voltage: int
    current: int
    limit0: int
    limit4: int


def require(ok, message):
    if not ok:
        sys.exit(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    stages = {"idle": (5, []), "pair": (15, [0, 4]),
              "all": (180, range(8)), "recovery": (30, [])}
    samples = {name: [] for name in stages}
    loads = {}
    phase = None
    order = []
    passed = False
    for line in map(str.strip, args.log.read_text().splitlines()):
        if not line or line.startswith("#"):
            continue
        require(not passed, "Unexpected data after completion")
        if line == "Monterey CPU stress passed":
            passed = True
            continue
        tag, *fields = line.split()
        if tag == "SAMPLE":
            stamp, stage, _sensor, *values = fields
            require(stage in stages, f"Unknown stage {stage}")
            if stage != phase:
                order.append(stage)
                phase = stage
            hot, batt, rpm, pwm, uv, ua, limit0, limit4 = map(int, values)
            require(0 < hot < 82000 and 0 < batt < 40000 and rpm >= 1000 and
                    uv >= 3500000 and pwm in (120, 255), f"Bad sample at {stamp}")
            rows = samples[stage]
            if rows:
                require(0 < float(stamp) - rows[-1].uptime < 2, f"Sample gap at {stamp}")
            rows.append(Sample(float(stamp), hot, batt, rpm, uv, ua, limit0, limit4))
        elif tag == "LOAD":
            cpu, sec, cycles, ns, blocks = map(int, fields)
            key = (phase, cpu, sec)
            require(key not in loads and min(cycles, ns, blocks) > 0,
                    f"Bad worker sample {key}")
            loads[key] = cycles, ns, blocks
        else:
            sys.exit(f"Unexpected line {line}")

    require(passed and order == list(stages), "Incomplete run")
    expected = set()
    for stage, (duration, cpus) in stages.items():
        rows = samples[stage]
        elapsed = rows[-1].uptime - rows[0].uptime
        require(duration - 0.1 <= elapsed <= duration + 3, f"Bad duration for {stage}")
        print(f"{stage}: {elapsed:.1f} s, peak {max(r.hottest for r in rows)/1000:.1f} C,"
              f" end {rows[-1].hottest/1000:.1f} C")
        expected.update((stage, cpu, sec) for cpu in cpus for sec in range(1, duration + 1))
    require(loads.keys() == expected, "Missing or unexpected worker samples")

    rows = samples["all"]
    for cpu in range(8):
        data = [loads["all", cpu, sec] for sec in range(1, 181)]
        cycles, ns, blocks = map(sum, zip(*data))
        require(ns >= 0.95 * 180e9, f"CPU{cpu} was busy less than 95% of the time")
        print(f"CPU{cpu}: {1000*cycles/ns:.1f} MHz, {ns/1e9:.2f} active seconds,"
              f" {blocks} blocks")
    for field, unit, scale in (("battery", "battery C", 1000), ("rpm", "RPM", 1),
                               ("voltage", "V", 1e6), ("current", "mA into battery", 1000),
                               ("limit0", "CPU0 limit MHz", 1000),
                               ("limit4", "CPU4 limit MHz", 1000)):
        # The first sample precedes the workers and the last can follow their exit.
        values = [getattr(r, field) / scale for r in rows[1:-1]]
        print(f"{unit}: min {min(values):.3f}, mean {mean(values):.3f}, max {max(values):.3f}")
    print("Monterey stress log verified")


if __name__ == "__main__":
    try:
        main()
    except ValueError as exc:
        sys.exit(f"Invalid log data: {exc}")
