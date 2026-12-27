#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the optional Quest SyncBoss DTBs and their unmodified base variants."""

import sys
from pathlib import Path

import libfdt


def check(board, variant, enabled):
    def prop(node, name):
        return board.getprop(board.path_offset(node), name)

    def cells(node, name):
        return prop(node, name).as_uint32_list()

    def require(value, label):
        if not value:
            raise SystemExit(f"SyncBoss check failed for {variant} {label}")

    bus = "/soc@0/spi@c1ba000"
    mcu = bus + "/syncboss@0"
    require(cells("/", "qcom,board-id") == [8, variant], "board id")
    status = "okay" if enabled else "disabled"
    require(prop(bus, "status").as_str() == status, "QUP6 status")
    if not enabled:
        require(board.path_offset(mcu, quiet=(libfdt.NOTFOUND,)) < 0, "opt-in")
        return

    require(prop("/aliases", "spi12").as_str() == bus, "spi12 alias")
    require(cells(bus, "dmas")[1::2] == [16, 17], "BAM pipes")
    require(prop(mcu, "compatible").as_str() == "oculus,syncboss", "driver")
    require(cells(mcu, "reg") == [0], "chip select")
    require(cells(mcu, "spi-max-frequency") == [8000000], "clock limit")
    for flag in ("spi-cpha", "spi-cpol", "oculus,syncboss-has-prox"):
        require(prop(mcu, flag) == b"", flag)
    tlmm = board.get_phandle(board.path_offset("/soc@0/pinctrl@3400000"))
    for name, pin, polarity in (("reset", 126, 1), ("wakeup", 119, 0), ("timesync", 10, 0)):
        require(cells(mcu, name + "-gpios") == [tlmm, pin, polarity], name)

    imu, = cells(mcu, "oculus,imu-core-supply")
    require(cells(mcu, "oculus,mag-core-supply") == [imu], "shared supply")
    rail = board.node_offset_by_phandle(imu)
    require(board.get_name(rail) == "l28", "L28")
    require(board.getprop(rail, "regulator-always-on") == b"", "always on")
    for limit in ("min", "max"):
        key = f"regulator-{limit}-microvolt"
        require(board.getprop(rail, key).as_uint32() == 1808000, key)
    for index in range(4):
        cam = f"/camera-power-{index}"
        require(cells(cam, "cell-index") == [index], cam)
        require(cells(cam, "pwdn-gpios") == [tlmm, 137 + index, 1], cam)
        require(cells(cam, "clocks")[1::2] == [39 + index, 106 + index], cam)


if __name__ == "__main__":
    root = Path(sys.argv[1]) / "arch/arm64/boot/dts/qcom"
    for name, board_id in (("pvt", 0x0e), ("pvt-b", 0x0c)):
        for suffix in ("", "-syncboss"):
            path = root / f"msm8998-oculus-monterey-{name}-sdc{suffix}.dtb"
            check(libfdt.Fdt(path.read_bytes()), board_id, bool(suffix))
            print(f"{path.name} passed")
