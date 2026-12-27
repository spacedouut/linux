#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a Samsung Quest DTB against the matching 4.4 DTB."""

import argparse
from pathlib import Path
from struct import iter_unpack

import libfdt


def enabled(tree, node):
    status = tree.getprop(node, "status", quiet=(libfdt.NOTFOUND,))
    return status in (-libfdt.NOTFOUND, b"okay\0", b"ok\0")


def reservations(tree, *, require_nomap=False):
    """Read active fixed ranges, ignoring dynamic pools and stale unit names."""
    parent = tree.path_offset("/reserved-memory")
    missing = (libfdt.NOTFOUND,)
    node = tree.first_subnode(parent, quiet=missing)
    while node >= 0:
        reg = tree.getprop(node, "reg", quiet=missing)
        if enabled(tree, node) and isinstance(reg, (bytes, bytearray)):
            if require_nomap and (tree.getprop(node, "no-map", quiet=missing) != b""
                                  or tree.getprop(node, "reusable", quiet=missing) != -libfdt.NOTFOUND):
                raise SystemExit(f"unsafe reservation: {tree.get_name(node)}")
            for start, size in iter_unpack(">QQ", reg):
                yield start, start + size
        node = tree.next_subnode(node, quiet=missing)


def check_audio(board, parser, expected):
    adsp = board.path_offset("/soc@0/remoteproc@17300000")
    apr = board.path_offset("/soc@0/remoteproc@17300000/glink-edge/apr")
    if any(enabled(board, node) != expected for node in (adsp, apr)):
        parser.error("ADSP and APR must be enabled only on the audio variant")
    if not expected:
        return

    for service in (3, 4, 7, 8):
        node = board.subnode_offset(apr, f"service@{service}")
        domain = board.getprop(node, "qcom,protection-domain", quiet=(libfdt.NOTFOUND,))
        if domain != b"avs/audio\0msm/adsp/audio_pd\0":
            parser.error(f"APR service {service} must wait for the ADSP audio domain")

    tlmm = board.path_offset("/soc@0/pinctrl@3400000")
    pins = board.get_phandle(tlmm)
    amps = board.subnode_offset(tlmm, "amps-off-state")
    if (board.get_phandle(amps) not in board.getprop(tlmm, "pinctrl-0").as_uint32_list()
            or board.getprop(amps, "pins").as_stringlist() != ["gpio51", "gpio54"]
            or board.getprop(amps, "output-low") != b""
            or board.getprop(amps, "bias-pull-down") != b""):
        parser.error("both amplifiers must start disabled")

    card = board.path_offset("/sound")
    spi = board.path_offset("/soc@0/spi@c179000/audio-codec@0")
    ctl = board.path_offset("/soc@0/i2c@c1b6000/audio-codec@2c")
    smmu = board.path_offset("/soc@0/iommu@5100000")
    if not all(enabled(board, n) for n in (card, spi, ctl, smmu,
                                            board.parent_offset(spi), board.parent_offset(ctl))):
        parser.error("incomplete CM7104 audio path")
    afe = board.subnode_offset(board.subnode_offset(apr, "service@4"), "dais")
    asm = board.subnode_offset(board.subnode_offset(apr, "service@7"), "dais")
    for node, prop, values in (
        (card, "speaker-gpios", [pins, 54, 0]),
        (card, "headphone-gpios", [pins, 51, 0]),
        (card, "hp-det-gpios", [pins, 43, 1, pins, 44, 1]),
        (spi, "reset-gpios", [pins, 64, 1]),
        (spi, "enable-gpios", [pins, 53, 0]),
        (spi, "cmedia,control", [board.get_phandle(ctl)]),
        (asm, "iommus", [board.get_phandle(smmu), 1]),
        (board.subnode_offset(afe, "dai@10"), "qcom,sd-lines", [1]),
        (board.subnode_offset(afe, "dai@11"), "qcom,sd-lines", [0]),
    ):
        if board.getprop(node, prop).as_uint32_list() != values:
            parser.error(f"wrong {prop} on {board.get_name(node)}")


def check_display(board, parser):
    mdss = board.path_offset("/soc@0/display-subsystem@c900000")
    hosts = [board.subnode_offset(mdss, f"dsi@{addr}") for addr in ("c994000", "c996000")]
    phys = [board.subnode_offset(mdss, f"phy@{addr}") for addr in ("c994400", "c996400")]
    panel = board.subnode_offset(hosts[0], "panel@0")
    if not all(enabled(board, n) for n in (mdss, panel, *hosts, *phys)):
        parser.error("incomplete bonded display")
    if board.getprop(mdss, "iommu-defer-attach") != b"" or not board.getprop(mdss, "resets"):
        parser.error("missing firmware scanout handoff")

    pll = board.get_phandle(phys[0])
    for index, host in enumerate(hosts):
        if board.getprop(host, "assigned-clock-parents").as_uint32_list() != [pll, 0, pll, 1]:
            parser.error(f"DSI{index} byte and pixel clocks must both use PLL0")
        for flag in ("qcom,dual-dsi-mode", "qcom,sync-dual-dsi"):
            if board.getprop(host, flag) != b"":
                parser.error(f"DSI{index} missing {flag}")
        master = board.getprop(host, "qcom,master-dsi", quiet=(libfdt.NOTFOUND,)) == b""
        if master != (index == 0):
            parser.error("only DSI0 may be master")

    def supply(name, voltage):
        node = board.node_offset_by_phandle(board.getprop(panel, name + "-supply").as_uint32())
        if not enabled(board, node) or any(
            board.getprop(node, f"regulator-{limit}-microvolt").as_uint32() != voltage
            for limit in ("min", "max")
        ):
            parser.error(f"invalid {name} supply")
        return node

    tlmm = board.get_phandle(board.path_offset("/soc@0/pinctrl@3400000"))
    pmi = board.get_phandle(board.path_offset("/soc@0/spmi@800f000/pmic@2/gpio@c000"))
    supply("vdd", 1880000)
    avdd = supply("avdd", 1800000)
    if board.getprop(avdd, "compatible").as_str() != "oculus,monterey-sdc-oled-avdd":
        parser.error("expected the two-panel AVDD handshake")
    for node, prop, expected in (
        (panel, "panel-reset-gpios", [tlmm, 8, 1, tlmm, 9, 1]),
        (avdd, "request-gpios", [tlmm, 5, 0, tlmm, 133, 0]),
        (avdd, "pmi-enable-gpios", [pmi, 1, 1]),
        (avdd, "avdd-enable-gpios", [tlmm, 25, 0]),
        (supply("vddio", 1800000), "gpio", [tlmm, 35, 0]),
        (supply("vci", 3300000), "gpio", [tlmm, 36, 0]),
    ):
        if board.getprop(node, prop).as_uint32_list() != expected:
            parser.error(f"wrong wiring or polarity on {board.get_name(node)} {prop}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--audio", action="store_true", help="expect the CM7104 audio variant")
    variant.add_argument("--ufs", action="store_true", help="expect the PVT B storage variant")
    variant.add_argument("--display", action="store_true", help="expect the PVT B display variant")
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    vendor = libfdt.Fdt(args.reference.read_bytes())
    board = libfdt.Fdt(args.candidate.read_bytes())
    for key in ("qcom,msm-id", "qcom,board-id"):
        if vendor.getprop(0, key) != board.getprop(0, key):
            parser.error(f"wrong {key}")

    expected = list(reservations(vendor))
    if len(expected) != 9:
        parser.error("expected nine fixed 4.4 Quest reservations")
    # Check both splash locations even when supplied only one reference.
    expected.append((0x9d400000, 0x9fa00000))
    regions = sorted(reservations(board, require_nomap=True))
    for (_, end), (start, _) in zip(regions, regions[1:]):
        if start < end:
            parser.error(f"overlapping reservations at {start:#x}")

    # A single downstream reservation can cover several upstream carveouts.
    for start, end in expected:
        covered = sum(max(0, min(end, hi) - max(start, lo)) for lo, hi in regions)
        if covered != end - start:
            parser.error(f"incomplete coverage of [{start:#x}, {end:#x})")

    check_audio(board, parser, args.audio)
    wrapper = board.path_offset("/soc@0/usb@a8f8800")
    core = board.subnode_offset(wrapper, "usb@a800000")
    phy = board.path_offset("/soc@0/phy@c012000")
    if not all(enabled(board, node) for node in (wrapper, core, phy)):
        parser.error("USB controller or PHY disabled")
    if (board.getprop(wrapper, "qcom,select-utmi-as-pipe-clk", quiet=(libfdt.NOTFOUND,)) != b""
            or board.getprop(core, "dr_mode").as_str() != "peripheral"
            or board.getprop(core, "maximum-speed").as_str() != "high-speed"
            or board.getprop(core, "phys").as_uint32_list() != [board.get_phandle(phy)]):
        parser.error("expected a USB2 peripheral using the UTMI clock")

    ufs = board.path_offset("/soc@0/ufshc@1da4000")
    ufsphy = board.path_offset("/soc@0/phy@1da7000")
    if (args.ufs or args.display) and board.getprop(0, "qcom,board-id").as_uint32_list() != [8, 0x0c]:
        parser.error("optional tests require PVT B")
    if args.display:
        check_display(board, parser)
    elif enabled(board, board.path_offset("/soc@0/display-subsystem@c900000")):
        parser.error("unexpected display takeover")
    if args.ufs:
        if not enabled(board, ufs) or not enabled(board, ufsphy):
            parser.error("UFS host or PHY disabled")
        if board.getprop(ufs, "phys").as_uint32_list() != [board.get_phandle(ufsphy)]:
            parser.error("UFS host connected to wrong PHY")
    elif any(board.getprop(n, "status").as_str() != "disabled" for n in (ufs, ufsphy)):
        parser.error("RAM test must leave UFS host and PHY disabled")
    state = "enabled" if args.ufs else "disabled"
    print(f"{args.candidate.name}: IDs match, nine ranges covered, UFS {state}")


if __name__ == "__main__":
    main()
