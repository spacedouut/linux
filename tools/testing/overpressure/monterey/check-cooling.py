#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare Quest CPU corners, cooling maps and wiring to a Meta 4.4 DTB."""

import argparse
from pathlib import Path

import libfdt


def require(test, label):
    if not test:
        raise SystemExit(f"cooling check failed for {label}")


def cells(tree, node, key):
    return tree.getprop(node, key).as_uint32_list()


def child_nodes(tree, parent):
    end = (libfdt.NOTFOUND,)
    child = tree.first_subnode(parent, quiet=end)
    while child >= 0:
        yield child
        child = tree.next_subnode(child, quiet=end)


def check_tables(meta, board, cluster):
    old = meta.path_offset("/soc/qcom,cpu-clock-8998@179c0000")
    table = board.path_offset(f"/opp-table-cpu{cluster * 4}")
    require(board.getprop(table, "opp-shared") == b"", "OPP sharing")
    entries = []
    for child in child_nodes(board, table):
        freq = board.getprop(child, "opp-hz").as_uint64()
        mask, = cells(board, child, "opp-supported-hw")
        level, = cells(board, child, "required-opps")
        corner = board.node_offset_by_phandle(level)
        require(0 < mask <= 15, "unsupported speed bin")
        entries.append((freq, cells(board, corner, "opp-level")[0], mask))

    for speed_bin in range(4):
        prefix = f"perfcl-speedbin{speed_bin}" if cluster else "pwrcl-speedbin0"
        raw = cells(meta, old, f"qcom,{prefix}-v0")
        require(len(raw) % 5 == 0, prefix)
        # Filter on the core-count field, not just duplicate rates.
        rows = [(raw[i], raw[i + 4]) for i in range(0, len(raw), 5)
                if (raw[i + 1] >> 16) & 7 == 4]
        actual = sorted((hz, level) for hz, level, mask in entries if mask & (1 << speed_bin))
        require(actual == rows and rows[0][0] == 300000000, prefix)
        require(len(set(hz for hz, _ in rows)) == len(rows) < 40, "LUT order")


def check_maps(board, fan, battery):
    def phandle(path):
        return board.get_phandle(board.path_offset(path))

    osm = phandle("/soc@0/cpufreq@179c1000")
    cpr = phandle("/soc@0/power-controller@179c8000")
    tables = [phandle(f"/opp-table-cpu{i}") for i in (0, 4)]
    cpu = [f"/cpus/cpu@{i // 4 * 256 + i % 4:x}" for i in range(8)]
    tsens = [phandle(f"/soc@0/thermal@{addr}") for addr in ("10ab000", "10ae000")]
    sensors = {f"cpu{i}": [tsens[0], i + (1 if i < 4 else 3)] for i in range(8)}
    sensors.update({"gpu-bottom": [tsens[0], 12], "gpu-top": [tsens[0], 13],
                    "mem": [tsens[1], 2], "battery": [battery]})

    def trip(zone, name, kind, high, hyst):
        node = board.path_offset(f"{zone}/trips/{name}")
        require(board.getprop(node, "type").as_str() == kind and
                cells(board, node, "temperature") == [high] and
                cells(board, node, "hysteresis") == [hyst], zone + "/" + name)
        return board.get_phandle(node)

    def check_map(zone, index, handle, devices):
        node = board.path_offset(f"{zone}/cooling-maps/map{index}")
        require(handle and cells(board, node, "trip") == [handle] and
                cells(board, node, "cooling-device") == devices, zone + " cooling map")

    for name, spec in sensors.items():
        zone = f"/thermal-zones/{name}-thermal"
        node = board.path_offset(zone)
        require(cells(board, node, "thermal-sensors") == spec and
                cells(board, node, "polling-delay") == [1000], zone)
        limits = (48000, 2000) if name == "battery" else (85000, 1000)
        check_map(zone, 1, trip(zone, "fan-trip", "active", *limits), [fan, 0, 1])

    for i, path in enumerate(cpu):
        node = board.path_offset(path)
        domain = i // 4
        require(cells(board, node, "power-domains") == [cpr, domain] and
                cells(board, node, "qcom,freq-domain") == [osm, domain] and
                cells(board, node, "operating-points-v2") == [tables[domain]] and
                cells(board, node, "#cooling-cells") == [2], path)
        zone = f"/thermal-zones/cpu{i}-thermal"
        require(cells(board, board.path_offset(zone), "polling-delay-passive") == [250], path)
        trip(zone, "cpu-crit", "critical", 110000, 2000)
        devices = []
        for sibling in cpu[domain * 4:domain * 4 + 4]:
            devices.extend([phandle(sibling), 0xffffffff, 0xffffffff])
        check_map(zone, 0, trip(zone, "trip-point0", "passive", 75000, 2000), devices)


def check_lmh(meta, board, enabled):
    for cluster, address in enumerate(("179ce800", "179cc800")):
        old = meta.path_offset(f"/soc/qcom,cpu-clock-8998@179c0000/qcom,limits-dcvs@{cluster}")
        node = board.path_offset(f"/soc@0/lmh@{address}")
        state = "okay" if enabled else "disabled"
        require(board.getprop(node, "status").as_str() == state, f"LMh {cluster} status")
        require(cells(board, node, "interrupts") == cells(meta, old, "interrupts"), "LMh IRQ")
        cpu = f"/cpus/cpu@{cluster * 0x100:x}"
        require(cells(meta, meta.path_offset(cpu), "qcom,lmh-dcvs") == [meta.get_phandle(old)]
                and cells(board, node, "cpus") == [board.get_phandle(board.path_offset(cpu))],
                "LMh cluster")
        for name, temp in (("arm", 65000), ("low", 94500), ("high", 95000)):
            require(cells(board, node, f"qcom,lmh-temp-{name}-millicelsius") == [temp],
                    f"LMh {name} trip")


def check_usb3(board):
    wrapper = board.path_offset("/soc@0/usb@a8f8800")
    core = board.subnode_offset(wrapper, "usb@a800000")
    hs = board.path_offset("/soc@0/phy@c012000")
    ss = board.path_offset("/soc@0/phy@c010000")
    cc = board.path_offset("/soc@0/spmi@800f000/pmic@2/typec@1300")
    connector = board.subnode_offset(cc, "connector")
    for node in (cc, wrapper, hs, ss):
        require(board.getprop(node, "status").as_str() == "okay", board.get_name(node))
    require(board.getprop(wrapper, "qcom,select-utmi-as-pipe-clk",
                          quiet=(libfdt.NOTFOUND,)) == -libfdt.NOTFOUND, "PIPE clock")
    require(board.getprop(core, "dr_mode").as_str() == "peripheral" and
            board.getprop(core, "maximum-speed").as_str() == "super-speed" and
            board.getprop(core, "phy-names").as_stringlist() == ["usb2-phy", "usb3-phy"] and
            cells(board, core, "phys") == [board.get_phandle(hs), board.get_phandle(ss)] and
            board.getprop(core, "snps,dis-u1-entry-quirk") == b"" and
            board.getprop(core, "snps,dis-u2-entry-quirk") == b"", "DWC3 peripheral")
    require(cells(board, cc, "interrupts") == [2, 0x13, 7, 1] and
            board.getprop(connector, "power-role").as_str() == "sink" and
            board.getprop(connector, "data-role").as_str() == "device" and
            board.getprop(ss, "orientation-switch") == b"", "Type-C sink")

    def endpoint(node, index):
        ports = board.subnode_offset(node, "ports")
        return board.subnode_offset(board.subnode_offset(ports, f"port@{index}"), "endpoint")

    for left, right in [(endpoint(connector, 0), endpoint(core, 0)),
                        (endpoint(connector, 1), endpoint(ss, 0)),
                        (endpoint(ss, 1), endpoint(core, 1))]:
        require(cells(board, left, "remote-endpoint") == [board.get_phandle(right)] and
                cells(board, right, "remote-endpoint") == [board.get_phandle(left)],
                "Type-C graph")

    for node, supply, rail, uv in [(hs, "vdd", "l1", 880000), (hs, "vdda12", "l2", 1200000),
                                   (hs, "vdda-pll", "l12", 1800000),
                                   (hs, "vdda-phy-dpdm", "l24", 3088000),
                                   (ss, "vdda-phy", "l1", 880000),
                                   (ss, "vdda-pll", "l2", 1200000)]:
        reg = board.node_offset_by_phandle(cells(board, node, supply + "-supply")[0])
        require(board.get_name(reg) == rail and
                board.getprop(reg, "regulator-allow-set-load") == b"" and
                all(cells(board, reg, f"regulator-{key}-microvolt") == [uv]
                    for key in ("min", "max")), f"{board.get_name(node)} {supply}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--fan-only", action="store_true", help="check cooling without CPU clocks")
    mode.add_argument("--inactive", action="store_true", help="check a non-cooling tree")
    mode.add_argument("--lmh", action="store_true", help="require both LMh clusters enabled")
    parser.add_argument("--usb3", action="store_true", help="check sink, PHY rails and routing")
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    meta = libfdt.Fdt(args.reference.read_bytes())
    board = libfdt.Fdt(args.candidate.read_bytes())
    require(cells(meta, 0, "qcom,board-id") == cells(board, 0, "qcom,board-id"), "board ID")
    for path in ("/soc@0/cpufreq@179c1000", "/soc@0/power-controller@179c8000",
                 "/soc@0/power-manager@17812000", "/soc@0/power-manager@17912000",
                 "/soc@0/spmi@800f000/pmic@2/battery@4100"):
        disabled = args.inactive or (args.fan_only and not path.endswith("/battery@4100"))
        expected = "disabled" if disabled else "okay"
        require(board.getprop(board.path_offset(path), "status").as_str() == expected, path)
    if args.usb3:
        check_usb3(board)
    check_lmh(meta, board, args.lmh)
    if args.inactive:
        require(board.path_offset("/pwm-fan", quiet=(libfdt.NOTFOUND,)) == -libfdt.NOTFOUND,
                "unexpected fan node")
        print(f"{args.candidate.name} leaves CPU scaling and fan control off")
        return
    for cluster in (0, 1):
        check_tables(meta, board, cluster)

    old = meta.path_offset("/oculus,fan")
    fan = board.path_offset("/pwm-fan")
    spmi = "/soc@0/spmi@800f000"
    lpg = board.path_offset(spmi + "/pmic@3/pwm")
    pack = board.path_offset(spmi + "/pmic@2/battery@4100")
    charger = board.path_offset(spmi + "/pmic@2/charger@1000")
    tlmm = board.path_offset("/soc@0/pinctrl@3400000")
    for node in (lpg, pack):
        require(board.getprop(node, "status").as_str() == "okay", board.get_name(node))
    require(board.getprop(charger, "status").as_str() == "disabled", "charger")
    require(cells(board, fan, "pwms") == [board.get_phandle(lpg), 5, 40000] and
            cells(board, fan, "cooling-levels") == cells(meta, old, "cooling-levels")[1:] and
            cells(board, fan, "fan-shutdown-percent") == [100], "fan PWM")
    require(cells(board, fan, "interrupt-parent") == [board.get_phandle(tlmm)] and
            cells(board, fan, "interrupts") == [26, 2] and
            cells(board, fan, "pulses-per-revolution") == [2], "tachometer")
    supply = board.node_offset_by_phandle(cells(board, fan, "fan-supply")[0])
    require(board.get_name(supply) == "l19" and
            cells(board, supply, "regulator-system-load") == [600000] and
            [cells(board, supply, f"regulator-{end}-microvolt")[0] for end in ("min", "max")]
            == cells(meta, old, "fan,vdd-voltage-level"), "L19")
    pwm, tach = map(board.node_offset_by_phandle, cells(board, fan, "pinctrl-0"))
    require(board.getprop(pwm, "pins").as_str() == "gpio8" and
            board.getprop(pwm, "function").as_str() == "func1" and
            cells(board, pwm, "power-source") == [1] and
            cells(board, pwm, "qcom,drive-strength") == [3] and
            board.getprop(tach, "pins").as_str() == "gpio26" and
            board.getprop(tach, "bias-pull-up") == b"" and
            cells(board, tach, "drive-strength") == [6], "fan pins")
    check_maps(board, board.get_phandle(fan), board.get_phandle(pack))
    print(f"{args.candidate.name} passed 4 speed bins, 8 CPU maps and 12 fan maps")


if __name__ == "__main__":
    main()
