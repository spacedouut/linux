#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only checks on Quest A after the installed system has started."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys


def check(root, session):
    # Paths used by Quest1-SteamOS bc10346afe36 device/holo-{steam-session,
    # frame-perf,battery,audio}.sh and comp_window_mdp{,_panels}.c.
    errors = []

    def expect(ok, message):
        if not ok:
            errors.append(message)

    def read(name):
        try:
            return (root / name).read_text().strip()
        except OSError as e:
            errors.append(f"{name}: {e.strerror}")
            return ""

    def device(name):
        path = root / "dev" / name
        expect(path.is_char_device(), f"missing character device /dev/{name}")
        if session:
            expect(os.access(path, os.R_OK | os.W_OK), f"session lacks access to /dev/{name}")

    def frequency(name):
        value = read(name)
        expect(value.isdecimal(), f"invalid frequency in {name}")
        expect(os.access(root / name, os.W_OK), f"session cannot write {name}")
        return int(value) if value.isdecimal() else 0

    if session:
        for name in ("binder", "hwbinder", "vndbinder", "kgsl-3d0", "ion", "dri/renderD128",
                     "snd/pcmC0D0p", "snd/pcmC0D0c"):
            device(name)
        gpu = "sys/class/kgsl/kgsl-3d0/devfreq/"
        low = frequency(gpu + "min_freq")
        high = frequency(gpu + "max_freq")
        rates = read(gpu + "available_frequencies").split()
        expect(0 < low <= high and rates and
               all(x.isdecimal() and int(x) >= 1000000 for x in rates),
               "unusable KGSL devfreq limits or Hz table")
        for cpu in (0, 4):
            name = f"sys/devices/system/cpu/cpu{cpu}/cpufreq/scaling_max_freq"
            expect(frequency(name) > 0, f"invalid CPU{cpu} limit")
        return errors

    expect(read("proc/1/comm") == "systemd", "PID 1 is not systemd")
    expect(read("run/quest1-root") == "legacy", "unexpected SteamOS root")
    mounts = read("proc/mounts").splitlines()
    expect(any(line.split()[1:3] == ["/", "overlay"] for line in mounts),
           "no overlay at /")
    disks = list(root.glob("sys/class/block/sd*/ro"))
    expect(len(disks) == 63 and all(read(p.relative_to(root)) == "1" for p in disks),
           "expected all 63 Quest A UFS nodes read-only")
    for name in ("ttyGS0", "fb0", "syncboss0"):
        device(name)
    gadget = root / "sys/kernel/config/usb_gadget/g1"
    udc = read("sys/kernel/config/usb_gadget/g1/UDC")
    expect(udc and read(f"sys/class/udc/{udc}/state") == "configured",
           "USB host has not configured the gadget")
    for function in ("acm.GS0", "ncm.usb0"):
        link = gadget / "configs/c.1" / function
        expect(link.is_symlink() and link.is_dir() and
               link.resolve() == gadget / "functions" / function, f"unlinked {function}")
    pid = read("run/monterey/udhcpd.pid")
    expect(pid.isdecimal() and "udhcpd" in read(f"proc/{pid}/cmdline").split("\0"),
           "no USB DHCP server")
    expect(any("192.168.77.1" in line.split()
               for line in read("proc/net/fib_trie").splitlines()), "recovery IPv4 address missing")
    expect((root / "sys/class/net/usb0").is_dir(), "no usb0 interface")
    expect(os.access(root / "sys/class/graphics/fb0/vsync_event", os.R_OK), "no fb0 vsync_event")
    expect(os.access(root / "sys/class/leds/lcd-backlight/brightness", os.W_OK),
           "no legacy brightness control")
    capacity = read("sys/class/power_supply/battery/capacity")
    expect(capacity.isdecimal() and 0 <= int(capacity) <= 100, "invalid battery capacity")
    expect(read("sys/class/power_supply/battery/status") in
           ("Charging", "Discharging", "Not charging", "Full"), "invalid charge status")
    for source in ("usb", "dc"):
        expect(read(f"sys/class/power_supply/{source}/online") in ("0", "1"),
               f"invalid {source} power status")
    expect(re.search(r"^ *0 \[.*\]: msm8998-cm710x", read("proc/asound/cards"), re.M),
           "holo-audio cannot find the expected card 0 driver")
    return errors


def mixer():
    # amixer -s can exit successfully with absent controls. Query each name.
    for name in ("PRI_MI2S_RX Audio Mixer MultiMedia1", "MultiMedia1 Mixer PRI_MI2S_TX",
                 "Speaker Switch", "Headphone Switch", "Mic Switch", "Speaker Volume",
                 "Headphone Volume", "Headphone Jack", "PRIM_MI2S_RX Format",
                 "PRIM_MI2S_TX Format", "PRIM_MI2S_RX Channels",
                 "PRIM_MI2S_TX Channels", "EQ Pre Gain", "MIC Volume",
                 *(f"EQ Band {i}" for i in range(1, 20))):
        result = subprocess.run(["amixer", "-c", "0", "cget", f"name={name}"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if result.returncode:
            yield f"missing mixer control {name}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--session", action="store_true", help="check permissions as steamos")
    args = parser.parse_args()
    if args.session != (os.geteuid() != 0):
        parser.error("run system checks as root and --session as the session user")
    failures = check(Path("/"), args.session)
    if not args.session:
        try:
            failures.extend(mixer())
        except OSError as exc:
            failures.append(str(exc))
    if failures:
        sys.exit("\n".join(failures))
    print("SteamOS session access passed" if args.session else "SteamOS system interfaces passed")
