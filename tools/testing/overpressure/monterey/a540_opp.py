#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Derive the PVT B A540 test table from the same unit's verified 4.4 capture."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re

import libfdt

# The PLL uses the exact rates in a5xx_power.c. CPR uses nominal clock rows.
RATES = (257000024, 342000000, 414000000, 515000097, 596000097, 670000048, 710000097)
MHZ = (180, 257, 342, 414, 515, 596, 670, 710)
CPR = "/soc/cpr4-ctrl@5061000"
VREG = CPR + "/thread@0/regulator"
GFX = "/soc/qcom,gfxcc@5065000"
KGSL = "/soc/qcom,kgsl-3d0@5000000"
S1 = "/soc/qcom,spmi@800f000/qcom,pm8005@5/regulator@1400"
ACC = "/soc/regulator@1fcf004"


def require(ok, what):
    if not ok:
        raise ValueError("A540 calibration: " + what)


def anchors(log):
    # Meta 6929f734ce0e drivers/regulator/cpr3-mmss-regulator.c logs the
    # raw values BEFORE DT adjustments. Refuse partial/forced bins and
    # truncated, mixed or duplicate probe records.
    lines = [line.split(b"gfx_corner: ", 1)[1] for line in log.splitlines()
             if b"gfx_corner: " in line]
    require(len(lines) == 6 and lines[1] == b"CPR limitation = none" and
            log.count(b"gfx: Default CPR mode = closed-loop") == 1, "unsupported CPR probe")
    match = re.fullmatch(rb"CPR fusing revision = ([0-7])", lines[0])
    require(match, "missing fusing revision")
    rev = int(match[1])
    bases = (516000, 628000, 752000, 924000) if rev else (616000, 740000, 828000, 1024000)
    raw = []
    for i, base in enumerate(bases):
        match = re.fullmatch(rb"fuse_corner\[(\d)\] open-loop= +(\d{6,7}) uV", lines[i + 2])
        require(match and int(match[1]) == i, "missing or misordered fuse corner")
        uv = int(match[2])
        step, rem = divmod(uv - base, 10000)
        require(not rem and -15 <= step <= 15, "invalid signed-magnitude fuse value")
        # Low corners with flags 0xe/0xf are printed as the minimum code.
        require(i >= 2 or -15 < step < 14, "ambiguous partial bin")
        raw.append(uv)
    return rev, raw


def levels(meta, evidence):
    # The private inventory is a trust anchor kept apart from the captures.
    # Only paths relative to the manifest are needed after deleting out/.
    manifest = json.loads(evidence.read_text())
    require(hashlib.sha256(meta.as_bytearray()).hexdigest() == manifest["reference_sha256"],
            "wrong live DTB digest")

    def read(name):
        path = evidence.parent / manifest[name]
        require(path.is_file() and not path.is_symlink(), "expected regular " + name)
        data = path.read_bytes()
        require(hashlib.sha256(data).hexdigest() == manifest[name + "_sha256"],
                "wrong " + name + " digest")
        return data

    rev, raw = anchors(read("dmesg"))

    def prop(path, key):
        return meta.getprop(meta.path_offset(path), key)

    def cells(path, key, expected):
        require(prop(path, key).as_uint32_list() == expected, key)

    def array(key, size):
        data = prop(VREG, "qcom," + key).as_uint32_list()
        if len(data) == 8 * size:
            data = data[rev * size:(rev + 1) * size]
        require(len(data) == size, key)
        return data

    cells("/", "qcom,board-id", [8, 12])
    cells("/", "qcom,msm-id", [319, 0x20001])
    require(prop("/", "model").as_str() == "vs1 pvt b (SDC)", "wrong model")
    require(prop(CPR, "compatible").as_str() == "qcom,cpr4-msm8998-v2-mmss-regulator"
            and prop(GFX, "compatible").as_str() == "qcom,gfxcc-8998-v2", "wrong silicon")
    cells(CPR, "vdd-supply", [meta.get_phandle(meta.path_offset(S1))])
    cells(CPR, "mem-acc-supply", [meta.get_phandle(meta.path_offset(ACC))])
    cells(CPR, "qcom,voltage-step", [4000])
    cells(S1, "regulator-min-microvolt", [516000])
    cells(S1, "regulator-max-microvolt", [1052000])
    cells(S1, "qcom,enable-time", [500])
    cells(ACC, "reg", [0x1fcf004, 4])
    cells(ACC, "qcom,corner-acc-map", [1, 0])
    cells(ACC, "qcom,acc-sel-l1-bit-pos", [0])
    cells(ACC, "qcom,acc-sel-l1-bit-size", [1])
    cells(VREG, "qcom,mem-acc-voltage", [1, 1, 1, 2, 2, 2, 2, 2])
    cells(VREG, "qcom,cpr-fuse-corners", [4])
    cells(VREG, "qcom,cpr-fuse-combos", [8])
    cells(VREG, "qcom,cpr-corners", [8])
    cells(VREG, "qcom,cpr-corner-fmax-map", [1, 3, 5, 8])
    cells(VREG, "qcom,corner-frequencies", [mhz * 1000000 for mhz in MHZ])
    cells(VREG, "qcom,allow-aging-voltage-adjustment", [0])
    require(prop(VREG, "qcom,allow-voltage-interpolation") == b"" and
            prop(VREG, "qcom,cpr-scaled-open-loop-voltage-as-ceiling") == b"" and
            meta.getprop(meta.path_offset(VREG), "qcom,cpr-open-loop-voltage-adjustment",
                         quiet=(libfdt.NOTFOUND,)) == -libfdt.NOTFOUND,
            "unsupported open-loop policy")
    cells(KGSL, "qcom,chipid", [0x05040001])
    cells(KGSL, "qcom,initial-pwrlevel", [6])
    cells(KGSL, "qcom,lm-limit", [6000])
    for i, mhz in enumerate((*reversed(MHZ[1:]), 27)):
        node = KGSL + f"/qcom,gpu-pwrlevels/qcom,gpu-pwrlevel@{i}"
        cells(node, "reg", [i])
        cells(node, "qcom,gpu-freq", [mhz * 1000000])
    mx = [128, 128, 128, 128, 256, 256, 384, 384]
    rows = [(mhz * 1000000, i + 1, mx[i]) for i, mhz in enumerate(MHZ)]
    cells(GFX, "qcom,gfxfreq-speedbin0", [0, 0, 0] + [v for row in rows for v in row])
    cells(GFX, "qcom,gfxfreq-mx-speedbin0",
          [0, 0] + [v for hz, _, level in rows for v in (hz, level)])

    # Meta cpr3-util.c: cpr3_interpolate subtracts a truncated quotient
    # from the high point. Round up to a PM8005 step, then clamp.
    adjust = array("cpr-open-loop-voltage-fuse-adjustment", 4)
    require(adjust == [60000, 0, 0, 0], "unexpected anchor adjustment")
    uv = [v + delta for v, delta in zip(raw, adjust)]
    require(uv == sorted(uv), "nonmonotonic fuse data")
    low, high = array("cpr-voltage-floor", 8), array("cpr-voltage-ceiling", 8)
    result = []
    for k, (a, b) in enumerate(((0, 2), (2, 4), (4, 7))):
        for i in range(a + 1, b + 1):
            v = uv[k + 1] - (MHZ[b] - MHZ[i]) * (uv[k + 1] - uv[k]) // (MHZ[b] - MHZ[a])
            require(0 < low[i] <= high[i], "invalid CPR bounds")
            v = max(low[i], min(high[i], (v + 3999) // 4000 * 4000))
            require(516000 <= v <= 1052000 and v % 4000 == 0 and
                    (not result or v >= result[-1][2]), "outside Quest S1 limits")
            result.append((RATES[i - 1], mx[i], v))

    # The old 257 MHz fixed vote used the upper anchor, i.e. the 342 MHz row.
    fixed = re.findall(rb"(?:regulator-(?:min|max)-microvolt|opp-microvolt)\s*=\s*<(\d+)>;",
                       read("fixed"))
    require([int(x) for x in fixed] == [result[1][2]] * 3, "wrong fixed-rail control")
    return result


def opp_name(rate):
    return "opp-257000000" if rate == RATES[0] else f"opp-{rate}"


def generate(table):
    yield "&pm8005_regulators {\n\ts1 {"
    yield f"\t\tregulator-min-microvolt = <{table[0][2]}>;"
    yield f"\t\tregulator-max-microvolt = <{table[-1][2]}>;"
    yield "\t};\n};\n\n&gpu_opp_table {"
    for rate, level, uv in table:
        yield f"\t{opp_name(rate)} {{"
        yield f"\t\topp-hz = /bits/ 64 <{rate}>;"
        yield f"\t\topp-level = <{level}>;"
        yield "\t\topp-supported-hw = <0xff>;"
        yield f"\t\topp-microvolt = <{uv}>;"
        yield "\t};"
    yield "};"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, required=True)
    parser.add_argument("--gpu-calibration", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    os.umask(0o077)
    try:
        points = levels(libfdt.Fdt(args.reference.read_bytes()), args.gpu_calibration)
        data = "\n".join(generate(points)) + "\n"
        with args.output.open("x") as stream:
            stream.write(data)
    except (ValueError, KeyError, TypeError, OSError, libfdt.FdtException) as exc:
        parser.error(str(exc))
