#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a saved stress-gpu log and summarize the active display samples."""
import argparse
from pathlib import Path
from statistics import mean


def require(condition, why):
    if not condition:
        raise SystemExit(why)


def check_workers(windows, loads, draw, seconds):
    require(windows.keys() == set(range(8)), "Missing CPU worker times")
    expected = {(cpu, sec) for cpu in range(8) for sec in range(1, seconds + 6)}
    require(loads.keys() == expected, "Missing CPU work samples")
    draw_start, draw_end = draw
    # The renderer logs microseconds. Worker timestamps are in nanoseconds.
    for cpu, (begin, end) in sorted(windows.items()):
        require(begin <= draw_start * 1000 and end >= draw_end * 1000,
                f"CPU{cpu} did not cover the full draw")
        # Discard the two partial seconds at the edges of the draw.
        rows = [loads[cpu, sec] for sec in range(1, seconds + 6)
                if begin + (sec - 1) * 10**9 >= draw_start * 1000
                and begin + sec * 10**9 <= draw_end * 1000]
        require(len(rows) >= seconds - 1, f"Short CPU{cpu} window")
        cycles, ns, blocks = map(sum, zip(*rows))
        require(ns >= 0.95 * len(rows) * 1e9, f"Low CPU{cpu} activity")
        if len(rows) >= 20:
            first, last = [1000 * sum(r[0] for r in part) / sum(r[1] for r in part)
                           for part in (rows[:10], rows[-10:])]
            print(f"CPU{cpu} first and last 10 s: {first:.1f} and {last:.1f} MHz")
        print(f"CPU{cpu}: {1000*cycles/ns:.1f} MHz, {ns/1e9:.2f} active seconds"
              f" of {len(rows)}, {blocks} blocks")


def check(lines, seconds, combined=False):
    windows, loads, cpu_temps = {}, {}, []
    draw = None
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
        if combined and tag == "CPU":
            now, stage, sensor, temp = fields
            require(0 < int(temp) < 82000, "Invalid CPU temperature")
            cpu_temps.append((float(now), stage, sensor, int(temp)))
        elif combined and tag == "CPU_TIME":
            cpu, begin, end = map(int, fields)
            require(cpu not in windows, "Duplicate CPU timing")
            windows[cpu] = begin, end
        elif combined and tag == "LOAD":
            cpu, sec, cycles, ns, blocks = map(int, fields)
            require((cpu, sec) not in loads and min(cycles, ns, blocks) > 0,
                    f"Invalid CPU{cpu} sample {sec}")
            loads[cpu, sec] = cycles, ns, blocks
        elif tag == "DRAW_TIME":
            require(draw is None, "Duplicate render times")
            start, end = map(int, fields)
            draw = start, end
        elif tag == "DISPLAY":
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
                                cpu0=cpu0, cpu4=cpu4, cap=cap, state=state,
                                busy=None if busy == "-" else int(busy)))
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
        elif line == ("Monterey combined stress passed" if combined else "Monterey GPU stress passed"):
            passed = True
        else:
            raise SystemExit(f"Unexpected line: {line}")

    require(passed and pixels == 2 and pending is None and len(frames) == seconds and
            stages == ["idle", "draw", "recovery"], "Incomplete GPU test")
    if draw:
        require(draw[1] - draw[0] == frames[-1][0], "Render timing mismatch")
    if combined:
        require(draw and len(cpu_temps) == len(samples), "Incomplete combined run")
        for row, (now, stage, sensor, temp) in zip(samples, cpu_temps):
            require((now, stage) == (row["time"], row["stage"]) and temp <= row["hot"],
                    f"Mismatched CPU reading at {now}")
        _, _, sensor, peak = max(cpu_temps, key=lambda entry: entry[3])
        print(f"Hottest CPU: {sensor} at {peak/1000:.1f} C")
        check_workers(windows, loads, draw, seconds)
    for stage, duration in zip(stages, (5, seconds, 30)):
        rows = [s for s in samples if s["stage"] == stage]
        elapsed = rows[-1]["time"] - rows[0]["time"]
        require(duration - 0.1 <= elapsed <= duration + 16, f"Bad {stage} duration")
        print(f"{stage}: {elapsed:.1f} s, hottest {max(s['hot'] for s in rows)/1000:.1f} C,"
              f" end {rows[-1]['hot']/1000:.1f} C")
    require(samples[-1]["state"] == "suspended", "GPU did not sleep")
    active = [s for s in samples if s["drawing"] and s["state"] == "active"]
    require(len(active) >= 0.9 * seconds, "Too few active samples")
    if combined:
        for policy in ("cpu0", "cpu4"):
            limits = [s[policy] for s in active]
            print(f"{policy} group limit: {min(limits)/1000:.1f} to"
                  f" {max(limits)/1000:.1f} MHz")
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
    parser.add_argument("--with-cpu", action="store_true")
    args = parser.parse_args()
    try:
        check(args.log.read_text().splitlines(), 12 if args.short else 240, args.with_cpu)
    except ValueError as err:
        raise SystemExit(f"Malformed stress log: {err}") from err
