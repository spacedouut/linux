#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Copy the RAM reader's fixed set of files over a USB serial port."""

import argparse
import base64
import hashlib
import os
from pathlib import Path
import select
import termios
import time
import tty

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
            return data.splitlines()[:-1]
    raise ValueError("Oversized reader response")


def save(lines, destination):
    lines = iter(lines)
    seen = set()
    for header in lines:
        name = header.removeprefix(b"FILE ").decode("ascii")
        if name not in LIBRARIES or name in seen or not header.startswith(b"FILE "):
            raise ValueError("Unexpected library name")
        digest = next(lines).split()[0]
        chunks = []
        for line in lines:
            if line == b"DONE":
                break
            chunks.append(line)
        else:
            raise ValueError("Incomplete library")
        contents = base64.b64decode(b"".join(chunks), validate=True)
        if (not contents.startswith(b"\x7fELF")
                or hashlib.sha256(contents).hexdigest().encode() != digest):
            raise ValueError(f"Invalid contents of {name}")
        with (destination / name).open("xb") as output:
            output.write(contents)
        seen.add(name)
        print(f"Verified {name}")
    if seen != LIBRARIES:
        raise ValueError("Missing " + ", ".join(sorted(LIBRARIES - seen)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="serial device for the Quest RAM reader")
    parser.add_argument("slot", choices=("a", "b"))
    parser.add_argument("directory", type=Path, help="new private directory")
    args = parser.parse_args()
    os.umask(0o077)
    with open(args.port, "r+b", buffering=0) as port:
        fd = port.fileno()
        previous = termios.tcgetattr(fd)
        tty.setraw(fd)
        try:
            status = request(fd, b"status", 4096)
            if not status or not status[0].startswith(b"Reader "):
                raise ValueError("Expected the Monterey RAM reader")
            if (f"system_{args.slot} is read-only".encode() not in status
                    or b"System unmounted" not in status):
                raise ValueError("Check the selected slot and the read-only mount")
            args.directory.mkdir(mode=0o700)
            save(request(fd, b"fetch", 96 * 1024 * 1024), args.directory)
        finally:
            termios.tcsetattr(fd, termios.TCSANOW, previous)
        os.write(fd, b"back\n")


if __name__ == "__main__":
    main()
