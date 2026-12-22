#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare a built RAM-test DTB with the sanitized 4.4 reference."""
import struct
import subprocess
import sys
from pathlib import Path

import libfdt

ROOT = Path(__file__).resolve().parents[4]
REFERENCE = ROOT / "Documentation/arm64/qcom/monterey/live-fdt.dts"


def prop(tree, node, name):
    value = tree.getprop(node, name, quiet=(libfdt.NOTFOUND,))
    return None if value == -libfdt.NOTFOUND else value


def ranges(tree):
    parent = tree.path_offset("/reserved-memory")
    if (tree.getprop(parent, "#address-cells").as_uint32(),
            tree.getprop(parent, "#size-cells").as_uint32()) != (2, 2):
        sys.exit("Expected 64-bit reserved memory ranges")

    node = tree.first_subnode(parent)
    while node >= 0:
        reg = prop(tree, node, "reg")
        if reg is not None and prop(tree, node, "status") != b"disabled\0":
            for base, size in struct.iter_unpack(">QQ", reg):
                yield base, base + size, tree.get_name(node)
        node = tree.next_subnode(node, quiet=(libfdt.NOTFOUND,))


def check_memory(reference, board):
    actual = sorted(ranges(board))
    for left, right in zip(actual, actual[1:]):
        if left[1] > right[0]:
            sys.exit(f"Overlapping reservations {left[2]} and {right[2]}")

    # One vendor range can span several adjacent Linux reservations.
    required = list(ranges(reference))
    for start, end, name in required:
        cursor = start
        for low, high, _ in actual:
            if low <= cursor < high:
                cursor = high
        if cursor < end:
            sys.exit(f"{name} is unprotected at {cursor:#x}")
    print(f"All {len(required)} fixed 4.4 memory ranges covered without overlaps")


def main():
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} path-to-monterey.dtb")
    reference = libfdt.Fdt(subprocess.check_output(
        ["dtc", "-q", "-I", "dts", "-O", "dtb", str(REFERENCE)]))
    board = libfdt.Fdt(Path(sys.argv[1]).read_bytes())
    for key in ("qcom,msm-id", "qcom,board-id"):
        if reference.getprop(0, key) != board.getprop(0, key):
            sys.exit(f"{key} differs from the reference headset")
    check_memory(reference, board)
    soc = "/soc@0/"
    for path in ("ufshc@1da4000", "phy@1da7000"):
        if prop(board, board.path_offset(soc + path), "status") != b"disabled\0":
            sys.exit(f"Internal storage enabled at {path}")
    for path in ("usb@a8f8800", "usb@a8f8800/usb@a800000",
                 "phy@c010000", "phy@c012000"):
        node = board.path_offset(soc + path)
        if prop(board, node, "status") not in (None, b"okay\0"):
            sys.exit(f"USB disabled at {path}")
    dwc3 = board.path_offset(soc + "usb@a8f8800/usb@a800000")
    if board.getprop(dwc3, "dr_mode").as_str() != "peripheral":
        sys.exit("USB must be in peripheral mode")
    print("Board IDs match, storage disabled, USB in peripheral mode")


if __name__ == "__main__":
    main()
