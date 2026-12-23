#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pack only the firmware requested by the Quest 1 radio test."""
import argparse
from pathlib import Path
import struct
import sys


def modem_files(folder):
    """Check the split ELF32 image against qcom_q6v5_mss and the PVT memory map."""
    mba = folder / "mba.mbn"
    mdt = folder / "modem.mdt"
    if not 0 < mba.stat().st_size <= 0x200000:
        sys.exit("MBA does not fit its 2 MiB reservation")
    data = mdt.read_bytes()
    if len(data) < 52 or data[:6] != b"\x7fELF\x01\x01":
        sys.exit("Expected a little-endian ELF32 modem image")
    offset, = struct.unpack_from("<I", data, 28)
    size, count = struct.unpack_from("<HH", data, 42)
    if offset != 52 or size != 32 or not 1 <= count <= 100 or 52 + 32 * count > len(data):
        sys.exit("Invalid modem program headers")

    files = [mba, mdt]
    regions = []
    relocatable = False
    for i in range(count):
        kind, pos, _, addr, length, mem, flags, _ = struct.unpack_from("<8I", data, 52 + 32 * i)
        if kind != 1 or not mem or flags & 0x7000000 == 0x2000000:
            continue  # Skip non-loadable sections and the Qualcomm hash segment.
        relocatable |= bool(flags & 0x8000000)
        regions.append((addr, addr + mem))
        if length > mem or (pos < len(data) and pos + length > len(data)):
            sys.exit(f"Invalid modem segment {i}")
        if length and pos >= len(data):
            segment = mdt.with_suffix(f".b{i:02d}")
            if segment.stat().st_size != length:
                sys.exit(f"Wrong size for {segment.name}")
            files.append(segment)
    if not regions:
        sys.exit("No modem segments")
    base = min(regions)[0] if relocatable else 0x8cc00000
    if any(lo < base or hi > base + 0x3000000 for lo, hi in regions):
        sys.exit("Modem does not fit the Quest's 48 MiB reservation")
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", type=Path)
    args = parser.parse_args()
    root = args.firmware.resolve()
    files = [root / "qca" / name for name in ("crbtfw21.tlv", "crnv21.bin")]
    if (root / "qcom/monterey").exists():
        files.extend(modem_files(root / "qcom/monterey"))
        files.append(root / "qcom/monterey/wlanmdsp.mbn")
        files.extend([root / "regulatory.db", root / "regulatory.db.p7s"])
        ath = root / "ath10k/WCN3990/hw1.0"
        files.extend([ath / "board.bin", ath / "firmware-5.bin"])

    dirs = set()
    for path in files:
        if not path.is_file() or not path.stat().st_size or any(c.isspace() for c in str(path)):
            sys.exit(f"Missing, empty or unsupported firmware path: {path.name}")
        dest = Path("/lib/firmware") / path.relative_to(root)
        for folder in reversed(dest.parents):
            if folder not in dirs and folder not in (Path("/"), Path("/lib")):
                print(f"dir {folder} 0755 0 0")
                dirs.add(folder)
        print(f"file {dest} {path} 0644 0 0")


if __name__ == "__main__":
    try:
        main()
    except OSError as exc:
        sys.exit(str(exc))
