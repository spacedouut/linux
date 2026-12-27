#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a single Quest A firmware staging directory before ramdisk packing."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import struct

WLAN = "ath10k/WCN3990/hw1.0/"
PROX = {"PROX_PS_CAL_VERSION", "PROX_PS_CANC", "PROX_PS_THDL", "PROX_PS_THDH"}
REQUIRED = {
    "CM710X.bin", "qcom/a530_pm4.fw", "qcom/a530_pfp.fw", "qcom/a540_gpmu.fw2",
    "qcom/monterey/mba.mbn", "qcom/monterey/wlanmdsp.mbn",
    "qca/crbtfw21.tlv", "qca/crnv21.bin", "regulatory.db", "regulatory.db.p7s",
    WLAN + "firmware-5.bin", WLAN + "board.bin",
}
# The installed radio service creates these on tmpfs with exclusive writes.
LATE = {"qcom/monterey/mba.mbn", "qcom/monterey/modem.mdt", "qcom/monterey/wlanmdsp.mbn",
        "qca/crbtfw21.tlv", "qca/crnv21.bin", WLAN + "board.bin"}
# Fixed PVT B carveouts checked against the flattened tree by check-integrated.py.
IMAGES = {
    "adsp.mdt": (0x89a00000, 0x1a00000),
    "qcom/monterey/modem.mdt": (0x8cc00000, 0x3000000),
    "qcom/monterey/a540_zap.mdt": (0x8ca00000, 0x100000),
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def check_image(path, base, size):
    # Qualcomm split ELF32, see drivers/soc/qcom/mdt_loader.c and
    # drivers/remoteproc/qcom_q6v5_mss.c. Segment numbers are PHDR indices.
    data = path.read_bytes()
    require(len(data) >= 52 and data[:6] == b"\x7fELF\x01\x01", f"{path.name}: bad ELF32")
    offset, = struct.unpack_from("<I", data, 28)
    stride, count = struct.unpack_from("<HH", data, 42)
    require(offset == 52 and stride == 32 and count >= 3 and
            offset + stride * count <= len(data), f"{path.name}: bad program headers")
    headers = list(struct.iter_unpack("<8I", data[offset:offset + stride * count]))
    require(headers[0][0] != 1 and offset + stride * count <= headers[0][4] <= len(data),
            f"{path.name}: invalid metadata length")
    loads = []
    hashed = False
    for i, (kind, pos, _, addr, length, memory, flags, _) in enumerate(headers):
        segment = path.with_suffix(f".b{i:02d}")
        if flags & 0x7000000 == 0x2000000:
            require(length > 0, f"{path.name}: empty hash")
            hashed = True
            if headers[0][4] + length == len(data) or pos + length <= len(data):
                continue
        elif kind == 1 and memory:
            require(length <= memory, f"{path.name}: oversized segment {i}")
            loads.append((addr, addr + memory, flags))
        else:
            continue
        if length:
            require(segment.is_file() and segment.stat().st_size == length,
                    f"{segment.name}: missing or wrong length")
    require(hashed and loads, f"{path.name}: expected hash and loadable segments")
    start = min(lo for lo, _, _ in loads) if any(f & (1 << 27) for _, _, f in loads) else base
    require(all(start <= lo < hi <= start + size and hi <= 1 << 32 for lo, hi, _ in loads),
            f"{path.name}: outside reserved memory")


def check_proximity(files):
    # Mirror read_cal_int() and prox_cal_valid() in syncboss_spi.c.
    if not PROX.intersection(files):
        return
    require(PROX.issubset(files), "incomplete proximity calibration")
    values = {}
    for name in PROX:
        with files[name].open("rb") as src:
            data = src.read(16)
        require(len(data) < 16 and re.fullmatch(rb"\+?[0-9]+\n?", data),
                "invalid proximity calibration format")
        values[name] = int(data, 10)
        require(values[name] <= 65535, "proximity value exceeds u16")
    require(values["PROX_PS_CAL_VERSION"] <= 255, "proximity version exceeds u8")
    require(values["PROX_PS_THDL"] < values["PROX_PS_THDH"], "invalid proximity thresholds")


def check(root, manifest, wireless=None, early=False, venus=False):
    files = {}
    for path in root.rglob("*"):
        require(not path.is_symlink(), "unexpected symlink in firmware")
        if not path.is_dir():
            require(path.is_file() and path.stat().st_size, "empty or special firmware file")
            files[path.relative_to(root).as_posix()] = path
    check_proximity(files)
    images = IMAGES.copy()
    if venus:
        images["qcom/monterey/venus.mdt"] = (0x8b400000, 0x500000)
    needed = REQUIRED | images.keys()
    if early or wireless:
        needed -= LATE
        require(not LATE.intersection(files) and
                not any(n.startswith("qcom/monterey/modem.b") for n in files),
                "radio files must come from the installed system")
    if wireless:
        for name in ("prepare", "start", "qrtr"):
            path = wireless / name
            require(path.is_file() and path.stat().st_size and os.access(path, os.X_OK),
                    f"missing executable wireless/{name}")
        module = wireless / "hci_uart.ko"
        with module.open("rb") as src:
            header = src.read(20)
        require(header[:6] == b"\x7fELF\x02\x01" and header[16:20] == b"\x01\0\xb7\0",
                "expected AArch64 hci_uart.ko")
    missing = needed - files.keys()
    require(not missing, "missing firmware: " + ", ".join(sorted(missing)))
    for name in files:
        if name.startswith(WLAN):
            require(name in REQUIRED, "unexpected ath10k file may override verified board data")
    for name, (base, size) in images.items():
        if name in needed:
            check_image(files[name], base, size)
    if manifest:
        # Never use manifest paths for reads. Compare against the staged inventory.
        hashes = {}
        for line in manifest.read_text().splitlines():
            match = re.fullmatch(r"([0-9a-f]{64}) [ *](?:\./)?(.+)", line)
            require(match, "expected sha256sum output relative to firmware root")
            digest, name = match.groups()
            require(name not in hashes, "duplicate firmware manifest entry")
            hashes[name] = digest
        require(files.keys() == hashes.keys(), "firmware inventory differs from manifest")
        for name, path in files.items():
            with path.open("rb") as src:
                require(hashlib.file_digest(src, "sha256").hexdigest() == hashes[name],
                        "firmware digest mismatch")
    return len(files)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", type=Path, help="directory supplied to ramdisk/build")
    parser.add_argument("--manifest", type=Path, help="trusted per-unit sha256sum list")
    parser.add_argument("--venus", action="store_true", help="require the PVT B Venus image")
    parser.add_argument("--early", action="store_true", help="expect deferred radio files")
    parser.add_argument("--wireless", type=Path,
                        help="ramdisk wireless payload, radios staged after handoff")
    args = parser.parse_args()
    try:
        count = check(args.firmware, args.manifest, args.wireless, args.early, args.venus)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    if args.early or args.wireless:
        print("Radio firmware deferred to the installed system, not verified here")
    if not (args.firmware / "PROX_PS_CAL_VERSION").is_file():
        print("No proximity calibration staged. Wear detection needs the unit's four PROX_PS files.")
    print(f"{count} staged files, split firmware and carveouts passed, "
          + ("SHA-256 verified" if args.manifest else "no digest manifest checked"))
