#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Emit GPU test files and dependencies for the ARM64 Monterey ramdisk."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("sysroot", type=Path)
parser.add_argument("program", type=Path, nargs="?")
parser.add_argument("--simulate", action="store_true")
parser.add_argument("--firmware", type=Path)
parser.add_argument("--vulkan", type=Path,
                    help="also package this ARM64 Vulkan test program and runtime")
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


if not args.program and not args.vulkan:
    parser.error("Supply a GPU test program")
install("lib/ld-linux-aarch64.so.1", root / lib / "ld-linux-aarch64.so.1")
if args.program:
    install("bin/gpu-eyes", args.program)
    install(lib / "libEGL_mesa.so.0", root / lib / "libEGL_mesa.so.0")
    install(lib / "gbm/dri_gbm.so", root / lib / "gbm/dri_gbm.so")
    driver = "swrast" if args.simulate else "msm"
    install(lib / f"dri/{driver}_dri.so", root / lib / f"dri/{driver}_dri.so")
    vendor = "usr/share/glvnd/egl_vendor.d/50_mesa.json"
    install(vendor, root / vendor)

if args.vulkan:
    install("bin/vk-draw", args.vulkan)
    install("bin/vulkaninfo", root / "usr/bin/vulkaninfo")
    for shader in ("fullscreen.vert.spv", "pattern.frag.spv"):
        src = args.vulkan.with_name(shader)
        install("usr/share/monterey/" + shader, src)
        with src.open("rb") as stream:
            if stream.read(4) != struct.pack("<I", 0x07230203):
                raise SystemExit(f"Invalid SPIR-V shader: {src}")
    # Keep software out of the headset image, even during driver discovery.
    driver = "lvp" if args.simulate else "freedreno"
    icd = f"usr/share/vulkan/icd.d/{driver}_icd.json"
    install(icd, root / icd)
    name = f"libvulkan_{driver}.so"
    install(lib / name, root / lib / name)

# Never run a target binary or use ldd on a foreign architecture.
todo = [p for p in files.values() if p.suffix not in (".json", ".spv")]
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
    # Match a5xx_ucode_check_version() after the four-byte file prefix.
    # The Quest PFP lacks WHERE_AM_I and faulted on each test draw.
    pfp = (fw / "a530_pfp.fw").read_bytes()
    if len(pfp) < 16 or (pfp[4] & 15) != 10 or not (pfp[12] & 15):
        raise SystemExit("Use the a530_pfp.fw and a530_pm4.fw pair from linux-firmware")
    # Quest 1 ships a split image. The header and metadata are also
    # present in the MDT. The actual program is only in b02.
    for suffix in ("mdt", "b00", "b01", "b02"):
        name = "a540_zap." + suffix
        install("lib/firmware/qcom/monterey/" + name, fw / name)
    header = (fw / "a540_zap.b00").read_bytes()
    metadata = (fw / "a540_zap.b01").read_bytes()
    if (fw / "a540_zap.mdt").read_bytes() != header + metadata:
        raise SystemExit("Quest GPU metadata does not match the split files")
    # ELF32 header followed by three program headers, as in mdt_loader.c.
    if (len(header) != 52 + 3 * 32 or not header.startswith(b"\x7fELF\x01\x01") or
            struct.unpack_from("<I", header, 28)[0] != 52 or
            struct.unpack_from("<HH", header, 42) != (32, 3)):
        raise SystemExit("Unexpected Quest GPU firmware header")
    kind, _, _, _, size, memory, flags, _ = struct.unpack_from("<8I", header, 52 + 2 * 32)
    if (kind != 1 or not (flags & (1 << 27)) or not 0 < size <= memory <= 8192 or
            (fw / "a540_zap.b02").stat().st_size != size):
        raise SystemExit("Missing, truncated or incompatible Quest GPU program")

for d in sorted(dirs - {"bin"}):
    print(f"dir /{d} 0755 0 0")
for dest, src in files.items():
    mode = "0644" if dest.startswith("lib/firmware/") or dest.endswith((".json", ".spv")) else "0755"
    print(f"file /{dest} {src} {mode} 0 0")
