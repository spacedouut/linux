#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Copy the RAM reader's fixed set of files over a USB serial port."""

import argparse
import base64
import hashlib
import json
import math
import os
from pathlib import Path
import select
import termios
import time
import tty

CALIBRATION = "camera_calibration_v2.json"
LIBRARIES = {
    "libsyncboss.so", "libqcameraoculushal.so", "libqcameradriver.so", "libqcamerahal.so",
}


def request(fd, command, limit):
    os.write(fd, command + b"\n")
    data = bytearray()
    end = time.monotonic() + 60
    while len(data) <= limit:
        if not select.select([fd], [], [], max(0, end - time.monotonic()))[0]:
            raise TimeoutError("USB reader timed out")
        chunk = os.read(fd, 65536)
        if not chunk:
            raise EOFError("USB reader disconnected")
        data.extend(chunk)
        if data.endswith(b"\nEND\n") or data == b"END\n":
            return bytes(data).splitlines()[:-1]
    raise ValueError("Oversized reader response")


def numbers(values, count):
    return (isinstance(values, list) and len(values) == count
            and all(type(x) in (float, int) and math.isfinite(x) for x in values))


def check_calibration(data, serial):
    if len(data) > 1024 * 1024:
        raise ValueError("Oversized calibration")
    doc = json.loads(data)
    if (not serial or doc["Device"]["SerialNumber"] != serial
            or doc["Metadata"]["Source"] != "Factory"):
        raise ValueError("Expected factory calibration for the selected headset")
    cameras = doc["CameraCalibration"]
    if sorted(camera["Id"] for camera in cameras) != ["0", "1", "2", "3"]:
        raise ValueError("Expected four distinct camera IDs")
    for camera in cameras:
        projection, lens = camera["Projection"], camera["Distortion"]
        params = projection["Coefficients"]
        if (camera["SensorType"] != "OV7251" or camera["ImageSize"] != [640, 480]
                or projection["Model"] != "PinholeSymmetric" or not numbers(params, 3)
                or params[0] <= 0 or not 0 <= params[1] < 640 or not 0 <= params[2] < 480
                or lens["Model"] != "Fisheye62" or not numbers(lens["Coefficients"], 8)):
            raise ValueError("Unexpected camera or lens parameters")
        matrix = camera["DeviceFromCamera"]
        if not numbers(matrix, 16) or matrix[-4:] != [0, 0, 0, 1]:
            raise ValueError("Invalid camera transform")
        rows = [matrix[i:i + 3] for i in (0, 4, 8)]
        for i, row in enumerate(rows):
            for j, other in enumerate(rows):
                dot = sum(x * y for x, y in zip(row, other))
                if abs(dot - int(i == j)) > 1e-4:
                    raise ValueError("Camera axes are not orthonormal")
        a, b, c = rows
        det = sum(a[i] * (b[i - 2] * c[i - 1] - b[i - 1] * c[i - 2]) for i in range(3))
        if abs(det - 1) > 1e-4:
            raise ValueError("Invalid camera rotation")


def save(lines, destination, serial=None):
    expected = {CALIBRATION} if serial is not None else LIBRARIES
    lines = iter(lines)
    seen = set()
    for header in lines:
        name = header.removeprefix(b"FILE ").decode("ascii")
        if name not in expected or name in seen or not header.startswith(b"FILE "):
            raise ValueError("Unexpected filename")
        digest = next(lines).split()[0]
        chunks = []
        for line in lines:
            if line == b"DONE":
                break
            chunks.append(line)
        else:
            raise ValueError("Incomplete file")
        contents = base64.b64decode(b"".join(chunks), validate=True)
        if ((name != CALIBRATION and not contents.startswith(b"\x7fELF"))
                or hashlib.sha256(contents).hexdigest().encode() != digest):
            raise ValueError(f"Invalid contents of {name}")
        if name == CALIBRATION:
            check_calibration(contents, serial)
        with (destination / name).open("xb") as output:
            output.write(contents)
        seen.add(name)
        print(f"Verified {name}")
    if seen != expected:
        raise ValueError("Missing " + ", ".join(sorted(expected - seen)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="serial device for the Quest RAM reader")
    parser.add_argument("slot", choices=("a", "b", "calibration"))
    parser.add_argument("--serial-file", type=Path, help="file with the expected fastboot serial")
    parser.add_argument("directory", type=Path, help="new private directory")
    args = parser.parse_args()
    if (args.slot == "calibration") != bool(args.serial_file):
        parser.error("Supply --serial-file only for calibration and always in that mode")
    serial = args.serial_file.read_text().strip() if args.serial_file else None
    os.umask(0o077)
    with open(args.port, "r+b", buffering=0) as port:
        fd = port.fileno()
        previous = termios.tcgetattr(fd)
        tty.setraw(fd)
        try:
            status = request(fd, b"status", 4096)
            if not status or not status[0].startswith(b"Reader "):
                raise ValueError("Expected the Monterey RAM reader")
            if serial is not None:
                required = {b"private is read-only", b"Calibration unmounted"}
                limit = 2 * 1024 * 1024
            else:
                required = {f"system_{args.slot} is read-only".encode(), b"System unmounted"}
                limit = 96 * 1024 * 1024
            if not required.issubset(status):
                raise ValueError("Check the selected slot and the read-only mount")
            args.directory.mkdir(mode=0o700)
            save(request(fd, b"fetch", limit), args.directory, serial)
        finally:
            termios.tcsetattr(fd, termios.TCSANOW, previous)
        os.write(fd, b"back\n")


if __name__ == "__main__":
    main()
