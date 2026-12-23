#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the Samsung display wiring and video mode in 4.4 Quest 1 trees."""
import argparse
import struct
import subprocess
import sys
from pathlib import Path

import libfdt

ROOT = Path(__file__).resolve().parents[4]
REFERENCE = ROOT / "Documentation/arm64/qcom/monterey/live-fdt.dts"
PANEL = "/soc/qcom,mdss_mdp@c900000/qcom,mdss_dsi_sdc_lightman_video"
DSI = "/soc/qcom,mdss_dsi@0/qcom,mdss_dsi_ctrl"
WLED = "/soc/qcom,spmi@800f000/qcom,pmi8998@3/qcom,leds@d800"
LINKS = ("qcom,config-select", "qcom,panel-supply-entries", "qcom,dsi-pref-prim-pan",
         "qcom,pmic-revid")


def properties(tree, path):
    """Compare references by node path even when the compiler renumbers them."""
    node = tree.path_offset(path)
    offset = tree.first_property_offset(node)
    while offset >= 0:
        prop = tree.get_property_by_offset(offset)
        name = prop.name
        if name in LINKS or name.endswith(("-gpio", "-supply")) or name == "gpio":
            handle, *args = prop.as_uint32_list()
            yield name, (tree.get_path(tree.node_offset_by_phandle(handle)), *args)
        elif name not in ("phandle", "linux,phandle"):
            yield name, bytes(prop)
        offset = tree.next_property_offset(offset, quiet=(libfdt.NOTFOUND,))


def settings(tree):
    for path in (PANEL, PANEL + "/config0", WLED, "/soc/oled_regulator@0",
                 "/soc/fixed_regulator@0", "/soc/fixed_regulator@1",
                 *(f"/soc/dsi_panel_pwr_supply_no_labibb/qcom,panel-supply-entry@{i}"
                   for i in range(4))):
        for name, value in properties(tree, path):
            yield (path, name), value
    for path in (DSI + "0@c994000", DSI + "1@c996000"):
        for name, value in properties(tree, path):
            if name in LINKS or name.endswith(("-gpio", "-supply")):
                yield (path, name), value


def packets(data):
    # Vendor DSI records have a seven-byte header and big-endian payload length.
    while data:
        if len(data) < 7:
            sys.exit("Truncated panel command header")
        size = int.from_bytes(data[5:7], "big")
        if not size or len(data) < 7 + size:
            sys.exit("Invalid panel command length")
        payload = data[7:7 + size]
        # mdss_dsi_dcs_swrite() ignores the padding byte on a short write.
        if data[0] == 5:
            payload = payload[:1]
        yield data[0], payload, data[4]
        data = data[7 + size:]


def describe(tree, log):
    panel = tree.path_offset(PANEL)
    config = tree.node_offset_by_phandle(tree.getprop(panel, "qcom,config-select").as_uint32())

    def timing(name):
        return tree.getprop(panel, "qcom,mdss-dsi-" + name).as_uint32()

    def dsc(name):
        return tree.getprop(config, "qcom,mdss-dsc-" + name).as_uint32()

    def total(axis, active):
        return active + sum(timing(axis + suffix) for suffix in
                            ("-front-porch", "-pulse-width", "-back-porch"))

    width, height = timing("panel-width"), timing("panel-height")
    hz = timing("panel-framerate")
    commands = packets(tree.getprop(panel, "qcom,mdss-dsi-on-command"))
    if (timing("bl-min-level"), timing("bl-max-level")) != (1, 255):
        sys.exit("Unexpected Samsung brightness range")
    pps = [cmd[1:] for _, cmd, _ in commands if cmd[0] == 0xe4]
    if len(pps) != 1 or len(pps[0]) < 16:
        sys.exit("Expected one Samsung DSC parameter block")
    # The panel's embedded DSC parameters must agree with the host encoder.
    data = pps[0]
    if (struct.unpack_from(">4H", data, 6) !=
            (height, width, dsc("slice-height"), dsc("slice-width")) or
            data[3] >> 4 != dsc("bit-per-component") or
            ((data[4] & 3) << 8 | data[5]) != dsc("bit-per-pixel") * 16):
        sys.exit("Panel and host disagree on DSC settings")
    if log:
        hsync = width + timing("h-front-porch")
        vsync = height + timing("v-front-porch")
        htotal, vtotal = total("h", width), total("v", height)
        clock = (htotal * vtotal * hz + 500) // 1000
        mode = (clock, width, hsync, hsync + timing("h-pulse-width"), htotal,
                height, vsync, vsync + timing("v-pulse-width"), vtotal)
        lines = log.read_text().splitlines()
        if "Panel timing " + " ".join(map(str, mode)) not in lines:
            sys.exit("Panel timing differs from the Samsung reference")
        for eye in ("left", "right"):
            if f"KMS {eye} {width}x{height} {hz} Hz {clock} kHz" not in lines:
                sys.exit(f"No matching KMS mode for {eye}")
            check_transfers(tree, panel, lines, eye)
    print(f"Samsung per eye {width} x {height} at {hz} Hz, "
          f"totals {total('h', width)} x {total('v', height)}")
    print(f"DSC slices {dsc('slice-width')} x {dsc('slice-height')}, "
          f"{dsc('bit-per-pixel')} compressed bits per pixel")


def check_transfers(tree, panel, lines, eye):
    """Compare all attempts, including the partial startup before the retry."""
    expected = []
    for phase in ("on", "off"):
        name = "qcom,mdss-dsi-" + phase + "-command"
        state = tree.getprop(panel, name + "-state").as_str()
        link = {"dsi_lp_mode": "LP", "dsi_hs_mode": "HS"}[state]
        for kind, data, delay in packets(tree.getprop(panel, name)):
            expected.append((f"tx {kind:02x} {link} {data.hex()}", delay))
        expected.append(("state " + phase, 0))
    # mdss_dsi_panel_bklt_dcs() sends one byte in LP mode on Lightman.
    # On the second startup the saved level replaces 255 before display-on.
    saved = 128 if eye == "left" else 64
    restart = list(expected)
    pos = restart.index(("tx 15 LP 51ff", 0))
    restart[pos] = (f"tx 15 LP 51{saved:02x}", 0)
    pos = expected.index(("state on", 0)) + 1
    levels = [1, 0, 255] if eye == "left" else [255, 64]
    expected[pos:pos] = [(f"tx 15 LP 51{level:02x}", 0) for level in levels]
    expected.extend(restart)
    if eye == "right":
        cut = next(i for i, (row, _) in enumerate(expected) if row.startswith("tx 39 LP e4"))
        expected = expected[:cut] + [("reject PPS", 0)] + expected

    prefix = f"mock-dsi dsi-{eye}: "
    events = [s[len(prefix):] for s in lines if s.startswith(prefix)]
    if len(events) != len(expected):
        sys.exit(f"{eye} expected {len(expected)} events, got {len(events)}")

    earliest = 0
    for i, (event, (want, delay)) in enumerate(zip(events, expected), 1):
        if event == "reject PPS" and want == event:
            continue
        tag, stamp, rest = event.split(" ", 2)
        if f"{tag} {rest}" != want:
            sys.exit(f"{eye} event {i} expected {want}, got {event}")
        if int(stamp) < earliest:
            sys.exit(f"{eye} event {i} arrived {earliest - int(stamp)} us too soon")
        earliest = int(stamp) + delay * 1000
    print(f"PASS {eye} commands, link modes and waits match the 4.4 Samsung tree")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", type=Path, help="QEMU display test console log")
    parser.add_argument("dtb", nargs="*", type=Path, help="vendor 4.4 DTB")
    args = parser.parse_args()
    if not args.dtb and not args.log:
        parser.error("provide a vendor DTB or --log")
    reference = libfdt.Fdt(subprocess.check_output(
        ["dtc", "-q", "-I", "dts", "-O", "dtb", str(REFERENCE)]))
    expected = dict(settings(reference))

    for path in args.dtb:
        tree = libfdt.Fdt(path.read_bytes())
        if tree.getprop(0, "qcom,board-id").as_uint32_list() not in ([8, 12], [8, 14]):
            sys.exit(f"{path.name} is not a Samsung PVT or PVT B board")
        actual = dict(settings(tree))
        for key in sorted(expected.keys() | actual.keys()):
            if actual.get(key) != expected.get(key):
                sys.exit(f"{path.name} differs at {key[0]} property {key[1]}")
        print(f"{path.name} matches the Samsung reference for both links and power supplies")
    describe(reference, args.log)


if __name__ == "__main__":
    try:
        main()
    except (libfdt.FdtException, OSError, ValueError) as error:
        sys.exit(str(error))
