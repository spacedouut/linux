#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a Samsung Quest DTB against the matching 4.4 DTB."""

import argparse
from pathlib import Path
from struct import iter_unpack, pack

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
    frontend = board.path_offset("/sound/multimedia-dai-link/cpu")
    for node, prop, values in (
        (frontend, "sound-dai", [board.get_phandle(asm), 0]),
        (board.subnode_offset(asm, "dai@0"), "direction", [0]),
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


def check_panel_resets(board, parser, display):
    tlmm = board.path_offset("/soc@0/pinctrl@3400000")
    missing = (libfdt.NOTFOUND,)
    hog = board.subnode_offset(tlmm, "panel-reset-hog", quiet=missing)
    if display:
        if hog >= 0:
            parser.error("panel reset GPIOs must be available to Lightman")
        return

    if (hog < 0 or not enabled(board, tlmm) or not enabled(board, hog)
            or board.getprop(hog, "gpio-hog", quiet=missing) != b""
            or board.getprop(hog, "gpios", quiet=missing) != pack(">4I", 8, 1, 9, 1)
            or board.getprop(hog, "output-high", quiet=missing) != b""
            or any(board.getprop(hog, p, quiet=missing) != -libfdt.NOTFOUND
                   for p in ("input", "output-low"))):
        parser.error("headless boot must assert both active-low panel resets")


def check_bluetooth(board, parser, expected):
    uart = board.path_offset("/soc@0/serial@c171000")
    if enabled(board, uart) != expected:
        parser.error("BLSP1 UART3 must be enabled only for Bluetooth")
    if not expected:
        return

    bt = board.subnode_offset(uart, "bluetooth")
    bam = board.path_offset("/soc@0/dma-controller@c144000")
    dma = board.get_phandle(bam)
    pins = board.path_offset("/soc@0/pinctrl@3400000/blsp1-uart3-on-state")
    if (board.getprop(board.path_offset("/aliases"), "serial1").as_str() != "/soc@0/serial@c171000"
            or board.getprop(uart, "pinctrl-0").as_uint32() != board.get_phandle(pins)):
        parser.error("wrong Bluetooth serial alias or pin control")
    for index, line in enumerate(("tx", "rx", "cts", "rfr"), 45):
        pin = board.subnode_offset(pins, line + "-pins")
        if (board.getprop(pin, "pins").as_str() != f"gpio{index}"
                or board.getprop(pin, "function").as_str() != "blsp_uart3_a"
                or board.getprop(pin, "drive-strength").as_uint32() != 2
                or board.getprop(pin, "bias-disable", quiet=(libfdt.NOTFOUND,)) != b""):
            parser.error(f"wrong Bluetooth {line} pin")

    wifi = board.path_offset("/soc@0/wifi@18800000")
    if (not enabled(board, bt) or not enabled(board, bam)
            or board.getprop(bt, "compatible").as_str() != "qcom,wcn3990-bt"
            or board.getprop(bt, "max-speed").as_uint32() != 3000000
            or board.getprop(bt, "clocks") != board.getprop(wifi, "clocks")
            or board.getprop(uart, "dmas").as_uint32_list() != [dma, 4, dma, 5]):
        parser.error("wrong WCN3990 UART, DMA or RF clock")

    for supply, rail, voltage in (
        ("vddio", "s4", 1800000),
        ("vddxo", "l7", 1800000),
        ("vddrf", "l17", 1304000),
        ("vddch0", "l25", 3312000),
    ):
        node = board.path_offset(f"/remoteproc/glink-edge/rpm-requests/regulators-0/{rail}")
        if (not enabled(board, node)
                or board.getprop(bt, supply + "-supply").as_uint32() != board.get_phandle(node)
                or board.getprop(node, "regulator-min-microvolt").as_uint32() != voltage
                or board.getprop(node, "regulator-max-microvolt").as_uint32() != voltage):
            parser.error(f"wrong Bluetooth regulator or limits for {supply}")


def check_wifi(board, parser, expected, bluetooth):
    modem = board.path_offset("/soc@0/remoteproc@4080000")
    wifi = board.path_offset("/soc@0/wifi@18800000")
    if any(enabled(board, node) != expected for node in (modem, wifi)):
        parser.error("modem and Wi-Fi must be enabled only on the Wi-Fi variant")
    if not expected:
        return

    smmu = board.path_offset("/soc@0/iommu@16c0000")
    handle = board.get_phandle(smmu)
    if not enabled(board, smmu) or board.getprop(wifi, "iommus").as_uint32_list() != [
        handle, 0x1900, handle, 0x1901
    ]:
        parser.error("expected both WCN3990 streams on ANOC2")

    for supply, rail, low, high in (
        ("vdd-0.8-cx-mx", "l5", 800000, 800000),
        ("vdd-1.8-xo", "l7", 1800000, 1800000),
        ("vdd-1.3-rfa", "l17", 1304000, 1304000),
        ("vdd-3.3-ch0", "l25", 3312000 if bluetooth else 3104000, 3312000),
    ):
        node = board.path_offset(f"/remoteproc/glink-edge/rpm-requests/regulators-0/{rail}")
        if (not enabled(board, node)
                or board.getprop(wifi, supply + "-supply").as_uint32() != board.get_phandle(node)
                or board.getprop(node, "regulator-min-microvolt").as_uint32() != low
                or board.getprop(node, "regulator-max-microvolt").as_uint32() != high):
            parser.error(f"wrong WCN3990 regulator or limits for {supply}")


def check_ufs_resources(board, parser):
    host = board.path_offset("/soc@0/ufshc@1da4000")
    phy = board.path_offset("/soc@0/phy@1da7000")
    rpm = "/remoteproc/glink-edge/rpm-requests/"

    def provider(path):
        node = board.path_offset(path)
        handle = board.get_phandle(node)
        if not handle or not enabled(board, node):
            parser.error(f"missing UFS provider {path}")
        return handle

    # GCC IDs from qcom,gcc-msm8998.h and LN_BB_CLK1 from qcom,rpmcc.h.
    gcc = provider("/soc@0/clock-controller@100000")
    ref = provider(rpm + "clock-controller")
    for node, prop, expected in (
        (host, "interrupts", [0, 265, 4]),
        (host, "lanes-per-direction", [2]),
        (host, "power-domains", [gcc, 1]),
        (host, "resets", [gcc, 17]),
        (phy, "resets", [board.get_phandle(host), 0]),
        (host, "clocks", [gcc, 109, gcc, 31, gcc, 108, gcc, 115,
                          ref, 80, gcc, 114, gcc, 112, gcc, 113]),
        (phy, "clocks", [ref, 80, gcc, 111, gcc, 168]),
    ):
        if board.getprop(node, prop).as_uint32_list() != expected:
            parser.error(f"wrong UFS {prop} on {board.get_name(node)}")

    for node, names in (
        (host, ["core_clk", "bus_aggr_clk", "iface_clk", "core_clk_unipro", "ref_clk",
                "tx_lane0_sync_clk", "rx_lane0_sync_clk", "rx_lane1_sync_clk"]),
        (phy, ["ref", "ref_aux", "qref"]),
    ):
        if board.getprop(node, "clock-names").as_stringlist() != names:
            parser.error(f"wrong UFS clock names on {board.get_name(node)}")

    for supply, load in (("vcc", 750000), ("vccq", 560000), ("vccq2", 750000)):
        if board.getprop(host, supply + "-max-microamp").as_uint32() != load:
            parser.error(f"wrong UFS {supply} load")

    for node, supply, rail, uv in (
        (host, "vcc", "l20", 2960000),
        (host, "vccq", "l26", 1200000),
        (host, "vccq2", "s4", 1800000),
        (phy, "vdda-phy", "l1", 880000),
        (phy, "vdda-pll", "l2", 1200000),
    ):
        path = rpm + "regulators-0/" + rail
        if board.getprop(node, supply + "-supply").as_uint32() != provider(path):
            parser.error(f"wrong UFS {supply} supply")
        for limit in ("min", "max"):
            key = f"regulator-{limit}-microvolt"
            if board.getprop(board.path_offset(path), key).as_uint32() != uv:
                parser.error(f"wrong UFS {rail} {key}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--audio", action="store_true", help="expect the CM7104 audio variant")
    variant.add_argument("--ufs", action="store_true", help="expect the PVT B storage variant")
    variant.add_argument("--display", action="store_true", help="expect a Samsung display variant")
    variant.add_argument("--wifi", action="store_true", help="expect PVT B display and Wi-Fi")
    variant.add_argument("--bluetooth", action="store_true", help="expect headless Bluetooth")
    variant.add_argument("--wifi-bluetooth", action="store_true", help="expect both radios headless")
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
    display = args.display or args.wifi
    board_id = board.getprop(0, "qcom,board-id").as_uint32_list()
    if (args.ufs or args.wifi) and board_id != [8, 0x0c]:
        parser.error("optional tests require PVT B")
    if display:
        variants = {
            (8, 0x0c): "oculus,monterey-pvt-b-sdc",
            (8, 0x0e): "oculus,monterey-pvt-sdc",
        }
        compatible = board.getprop(0, "compatible").as_stringlist()[0]
        if compatible != variants.get(tuple(board_id)):
            parser.error("wrong Samsung display variant")
    bluetooth = args.bluetooth or args.wifi_bluetooth
    check_bluetooth(board, parser, bluetooth)
    check_wifi(board, parser, args.wifi or args.wifi_bluetooth, bluetooth)
    check_panel_resets(board, parser, display)
    if display:
        check_display(board, parser)
    elif enabled(board, board.path_offset("/soc@0/display-subsystem@c900000")):
        parser.error("unexpected display takeover")
    if args.ufs:
        check_ufs_resources(board, parser)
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
