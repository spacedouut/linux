#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check physical routes on the opt-in Quest PVT B tracking-camera DTB."""

from pathlib import Path
import sys

import libfdt


def require(ok, field):
    if not ok:
        raise SystemExit(f"Camera check failed for {field}")


def verify(tree):
    def cells(node, key):
        return tree.getprop(node, key).as_uint32_list()

    def target(node, key):
        return tree.node_offset_by_phandle(cells(node, key)[0])

    require(cells(0, "qcom,board-id") == [8, 12], "board revision")
    camss = tree.path_offset("/soc@0/camera-subsystem@ca10000")
    require(tree.getprop(camss, "status").as_str() == "okay", "receiver")
    require(cells(camss, "iommus")[1::2] == list(range(0xc00, 0xc04)), "SMMU")
    for key, name in (("vdda-supply", "l2"), ("vdd-sec-supply", "l1")):
        require(tree.get_name(target(camss, key)) == name, key)

    for i in range(4):
        sensor = tree.path_offset(f"/camera-power-{i}")
        require(cells(sensor, "cell-index") == [i], "sensor ID")
        require(cells(sensor, "pwdn-gpios")[1:] == [137 + i, 1], "PWDN")
        require(cells(sensor, "clocks")[1::2] == [39 + i, 106 + i], "MCLK")
        for rail, name in (("vio", "s4"), ("vana", "l22"), ("vdig", "l14")):
            reg = target(sensor, f"cam_{rail}-supply")
            require(tree.get_name(reg) == name, rail)
        src = tree.path_offset(f"/camera-power-{i}/port/endpoint")
        dst = target(src, "remote-endpoint")
        require(target(dst, "remote-endpoint") == src, "return link")
        port = tree.parent_offset(dst)
        require(tree.parent_offset(tree.parent_offset(port)) == camss, "receiver")
        require(cells(port, "reg") == [min(i, 2)], "PHY")
        if i >= 2:
            require(cells(dst, "reg") == [i - 2], "split endpoint")
        for node in (src, dst):
            require(cells(node, "clock-lanes") == [3 if i == 3 else 1], "clock")
            require(cells(node, "data-lanes") == [2 if i == 3 else 0], "data")
    print("Verified PVT B camera rails, MCLK, four CSI routes and SMMU streams")


if __name__ == "__main__":
    verify(libfdt.Fdt(Path(sys.argv[1]).read_bytes()))
