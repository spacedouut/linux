#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Capture both QEMU scanouts while the guest owns the framebuffers."""
import hashlib
import json
import socket
import subprocess
import sys
from pathlib import Path


def capture(path, work):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.connect(str(path))
        with sock.makefile("rwb", buffering=0) as stream:
            def execute(cmd, **args):
                req = {"execute": cmd, "arguments": args}
                stream.write(json.dumps(req).encode() + b"\n")
                while True:
                    reply = json.loads(stream.readline())
                    if "error" in reply:
                        sys.exit(reply["error"])
                    if "return" in reply:
                        break

            json.loads(stream.readline())["QMP"]
            execute("qmp_capabilities")
            for eye in ("left", "right"):
                execute("screendump", device=eye, filename=str(work / f"{eye}.ppm"))
                execute("screendump", device=eye, format="png", filename=str(work / f"{eye}.png"))


def main():
    out, work = map(Path, sys.argv[1:3])
    path = work / "qmp"
    args = sys.argv[3:] + ["-qmp", f"unix:{path},server=on,wait=off"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as vm, (out / "display.log").open("w") as log:
        try:
            for line in vm.stdout:
                print(line, end="", flush=True)
                log.write(line)
                if line.strip() == "Capture both eyes":
                    capture(path, work)
                    vm.stdin.write("ok\n")
                    vm.stdin.flush()
            if vm.wait():
                sys.exit("QEMU failed")
        finally:
            if vm.poll() is None:
                vm.kill()

    log = (out / "display.log").read_text()
    if "Monterey display simulation passed" not in log or "WARNING:" in log or "BUG:" in log:
        sys.exit("Guest did not complete cleanly")
    previous = None
    for eye in ("left", "right"):
        ppm = (work / f"{eye}.ppm").read_bytes()
        header, pixels = ppm.split(b"\n255\n", 1)
        if header != b"P6\n1440 1600" or len(pixels) != 1440 * 1600 * 3:
            sys.exit(f"Wrong {eye} scanout dimensions")
        digest = hashlib.sha256(pixels).hexdigest()
        if digest == previous:
            sys.exit("Both displays show the same pattern")
        previous = digest
        if digest + f"  /{eye}.rgb" not in log:
            sys.exit(f"Incorrect pixels in {eye} scanout")
        (out / f"{eye}.png").write_bytes((work / f"{eye}.png").read_bytes())
        print(f"PASS {eye} scanout matches all 2,304,000 pixels")


if __name__ == "__main__":
    main()
