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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ufs", action="store_true", help="expect the PVT B storage variant")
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
    if args.ufs:
        if board.getprop(0, "qcom,board-id").as_uint32_list() != [8, 0x0c]:
            parser.error("UFS test requires PVT B")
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
