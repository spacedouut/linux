#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a saved stress-gpu log and summarize the active display samples."""
import argparse
from pathlib import Path
from statistics import mean


def require(condition, why):
    if not condition:
        raise SystemExit(why)


def check(lines, seconds):
    stamp = None
    pending = None
    samples = []
    frames = []
    counters = []
    stages = []
    passed = False
    pixels = 0
    for line in lines:
        if not line or line.startswith("#"):
            continue
        require(not passed, "Extra data after completion")
        tag, *fields = line.split()
        if tag == "DISPLAY":
            start, left, right, end = fields
            require(0 <= float(end) - float(start) < 0.1, "Slow display counter read")
            counters.append(((float(start) + float(end)) / 2, int(left, 0), int(right, 0)))
        elif tag == "GPU":
            require(pending is None, "Missing matching sensor sample")
            pending = fields
        elif tag == "SAMPLE":
            require(pending and pending[:2] == fields[:2], "GPU and sensor times differ")
            now, stage, sensor, *values = fields
            now = float(now)
            if stamp is not None:
                require(0 <= now - stamp < 2 and (stage != stages[-1] or now > stamp), f"Sampling gap at {stamp}")
            stamp = now
            if not stages or stages[-1] != stage:
                stages.append(stage)
            hot, batt, rpm, pwm, uv, ua, cpu0, cpu4 = map(int, values)
            bottom, top, hz, cap = map(int, pending[2:6])
            state, busy = pending[6:]
            pending = None
            require(0 < min(bottom, top) <= max(bottom, top) <= hot < 82000 and
                    0 < batt < 40000 and rpm >= 1000 and uv >= 3500000 and
                    pwm in (120, 255) and min(cpu0, cpu4, cap) > 0,
                    f"Invalid sample at {now}")
            samples.append(dict(time=now, stage=stage, sensor=sensor, hot=hot, batt=batt,
                                drawing=pixels == 1 and len(frames) < seconds,
                                rpm=rpm, uv=uv, ua=ua, bottom=bottom, top=top, hz=hz,
                                cap=cap, state=state, busy=None if busy == "-" else int(busy)))
        elif tag == "FRAME":
            us, pairs, left, right, degrees = map(int, fields)
            sec = len(frames) + 1
            require(stages[-1:] == ["draw"] and sec * 1e6 <= us < (sec + 1) * 1e6 and
                    0 < degrees <= 82 and min(pairs, left, right) > 0 and
                    (not frames or all(a > b for a, b in zip((pairs, left, right),
                                                             frames[-1][1:]))),
                    f"Missing frame progress at second {sec}")
            frames.append((us, pairs, left, right))
        elif line == "Shader readback passed":
            require(len(frames) == pixels * seconds, "Unexpected color check")
            pixels += 1
        elif line == "Monterey GPU stress passed":
            passed = True
        else:
            raise SystemExit(f"Unexpected line: {line}")

    require(passed and pixels == 2 and pending is None and len(frames) == seconds and
            stages == ["idle", "draw", "recovery"], "Incomplete GPU test")
    for stage, duration in zip(stages, (5, seconds, 30)):
        rows = [s for s in samples if s["stage"] == stage]
        elapsed = rows[-1]["time"] - rows[0]["time"]
        require(duration - 0.1 <= elapsed <= duration + 16, f"Bad {stage} duration")
        print(f"{stage}: {elapsed:.1f} s, hottest {max(s['hot'] for s in rows)/1000:.1f} C,"
              f" end {rows[-1]['hot']/1000:.1f} C")
    require(samples[-1]["state"] == "suspended", "GPU did not sleep")
    active = [s for s in samples if s["drawing"] and s["state"] == "active"]
    require(len(active) >= 0.9 * seconds, "Too few active samples")
    us, pairs, left, right = frames[-1]
    print(f"{pairs} pairs in {us/1e6:.3f} s, {pairs*1e6/us:.2f} pairs/s,"
          f" display events {left} and {right}")
    print(f"{len(active)} active samples, {sum(s['hz'] == 710000097 for s in active)}"
          f" at 710 MHz, {sum(s['cap'] < 710000097 for s in active)} capped")
    for key, scale in (("bottom", 1000), ("top", 1000), ("batt", 1000), ("rpm", 1),
                       ("uv", 1e6), ("ua", 1000), ("busy", 1)):
        vals = [s[key] / scale for s in active if s[key] is not None]
        if vals:
            print(f"{key}: min {min(vals):.3f}, mean {mean(vals):.3f}, max {max(vals):.3f}")
    if counters:
        require(len(counters) > 1 and active[0]["time"] <= counters[0][0] and
                counters[-1][0] <= active[-1]["time"], "Counter reads outside display test")
        for prev, cur in zip(counters, counters[1:]):
            require(all(a > b for a, b in zip(cur, prev)), "Display counter stopped")
        span = counters[-1][0] - counters[0][0]
        for i in (1, 2):
            rate = (counters[-1][i] - counters[0][i]) / span
            print(f"Display {i}: {rate:.3f} Hz across {span:.3f} seconds")
    return samples, frames


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--short", action="store_true")
    args = parser.parse_args()
    try:
        check(args.log.read_text().splitlines(), 12 if args.short else 240)
    except ValueError as err:
        raise SystemExit(f"Malformed stress log: {err}") from err
