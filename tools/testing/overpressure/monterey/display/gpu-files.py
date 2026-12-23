#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Emit gen_init_cpio entries for the ARM64 Mesa test and optional Quest firmware."""
import argparse
import os
from pathlib import Path
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("sysroot", type=Path)
parser.add_argument("program", type=Path)
parser.add_argument("--simulate", action="store_true")
parser.add_argument("--firmware", type=Path)
args = parser.parse_args()
prefix = os.getenv("CROSS_COMPILE", "aarch64-linux-gnu-")
lib = Path("usr/lib/aarch64-linux-gnu")
root = args.sysroot.resolve()
dirs = {"bin"}
files = {}


def install(dest, src):
    if not src.is_file() or any(c.isspace() for c in str(src)):
        raise SystemExit(f"Missing or invalid file: {src}")
    for parent in Path(dest).parents:
        if str(parent) != ".":
            dirs.add(str(parent))
    files[str(dest)] = src.resolve()


install("bin/gpu-eyes", args.program)
install("lib/ld-linux-aarch64.so.1", root / lib / "ld-linux-aarch64.so.1")
install(lib / "libEGL_mesa.so.0", root / lib / "libEGL_mesa.so.0")
install(lib / "gbm/dri_gbm.so", root / lib / "gbm/dri_gbm.so")
driver = "swrast" if args.simulate else "msm"
install(lib / f"dri/{driver}_dri.so", root / lib / f"dri/{driver}_dri.so")
vendor = "usr/share/glvnd/egl_vendor.d/50_mesa.json"
install(vendor, root / vendor)

# Never run a target binary or use ldd on a foreign architecture.
todo = [p for p in files.values() if p.suffix != ".json"]
while todo:
    binary = todo.pop()
    info = subprocess.check_output([prefix + "readelf", "-h", "-d", binary],
                                   text=True, env={**os.environ, "LC_ALL": "C"})
    if not re.search(r"Machine:\s+AArch64", info):
        raise SystemExit(f"Not ARM64: {binary}")
    for name in re.findall(r"\(NEEDED\).*?\[(.*?)\]", info):
        if name == "ld-linux-aarch64.so.1" or str(lib / name) in files:
            continue
        install(lib / name, root / lib / name)
        todo.append(root / lib / name)

if args.firmware and not args.simulate:
    fw = args.firmware
    for name in ("a530_pfp.fw", "a530_pm4.fw", "a540_gpmu.fw2"):
        install("lib/firmware/qcom/" + name, fw / name)
    install("lib/firmware/qcom/monterey/a540_zap.mdt", fw / "a540_zap.mdt")
    for part in sorted(fw.glob("a540_zap.b[0-9][0-9]")):
        install("lib/firmware/qcom/monterey/" + part.name, part)

for d in sorted(dirs - {"bin"}):
    print(f"dir /{d} 0755 0 0")
for dest, src in files.items():
    mode = "0644" if dest.startswith("lib/firmware/") or dest.endswith(".json") else "0755"
    print(f"file /{dest} {src} {mode} 0 0")
