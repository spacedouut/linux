#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Mutate the supplied build in memory and run synthetic firmware and ABI cases."""

import argparse
import hashlib
from pathlib import Path
import runpy
import struct
from tempfile import TemporaryDirectory
import unittest

import libfdt

HERE = Path(__file__).resolve().parent
board = runpy.run_path(str(HERE / "check-integrated.py"))
fw = runpy.run_path(str(HERE / "check-firmware.py"))
abi = runpy.run_path(str(HERE / "check-steamos.py"))


class Fixtures(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def put(self, name, data=b"1"):
        file = self.root / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(data)
        return file

    def test_config(self):
        check = board["check_config"]
        check(args.fragment, args.config, args.venus)
        original = args.config.read_text()
        if args.venus:
            bad = original.replace("CONFIG_VIDEO_QCOM_VENUS=y", "CONFIG_VIDEO_QCOM_VENUS=m")
            with self.assertRaisesRegex(ValueError, "VIDEO_QCOM_VENUS"):
                check(args.fragment, self.put("modular.config", bad.encode()), True)
        for key, bad in (("SCSI_UFS_QCOM", "m"), ("USB_CONFIGFS_NCM", "n"),
                         ("ANDROID_BINDER_DEVICES", '"binder"'), ("CPUSETS_V1", "n"),
                         ("SECURITY_SELINUX", "n"), ("HIGH_RES_TIMERS", "n"),
                         ("BT_HCIUART", "y"), ("UHID", "n"), ("INPUT_EVDEV", "n"),
                         ("HID_APPLE", "n"), ("HID_MICROSOFT", "n"), ("PLAYSTATION_FF", "n"),
                         ("DRM_MSM_A540_PRIVATE_VM", "n"), ("SYNCBOSS", "n")):
            with self.subTest(symbol=key):
                prefix = "CONFIG_" + key + "="
                lines = [prefix + bad if line.startswith(prefix) else line
                         for line in original.splitlines()]
                with self.assertRaisesRegex(ValueError, prefix[:-1]):
                    check(args.fragment, self.put("bad.config", "\n".join(lines).encode()))
        with self.assertRaisesRegex(ValueError, "duplicate"):
            check(args.fragment, self.put("dup", (original + "\nCONFIG_PACKET=y\n").encode()))

    def test_dt(self):
        class Parser:
            @staticmethod
            def error(message):
                raise ValueError(message)

        original = args.dtb.read_bytes()
        meta = libfdt.Fdt(args.reference.read_bytes())
        check = board["check_dt"]
        check(libfdt.Fdt(original), meta, Parser, args.usb3, venus=args.venus)
        if args.venus:
            with self.assertRaisesRegex(ValueError, "unexpected active"):
                check(libfdt.Fdt(original), meta, Parser, args.usb3)
            video = "/soc@0/video-codec@cc00000"
            tree = libfdt.Fdt(original)
            tree.resize(len(original) + 128)
            firmware = tree.add_subnode(tree.path_offset(video), "video-firmware")
            tree.setprop(firmware, "status", b"disabled\0")
            with self.assertRaisesRegex(ValueError, "secure firmware"):
                check(tree, meta, Parser, args.usb3, venus=True)
            tree = libfdt.Fdt(original)
            decoder = tree.path_offset(video + "/video-decoder")
            for node, prop, bad in (
                    (video, "firmware-name", b"venus.mbn\0"),
                    (video, "power-domains", bytes(tree.getprop(decoder, "power-domains"))),
                    (video, "iommus", bytes(8)),
                    ("/aliases", "video32", (video + "/video-encoder\0").encode())):
                tree = libfdt.Fdt(original)
                tree.setprop(tree.path_offset(node), prop, bad)
                with self.assertRaises((ValueError, libfdt.FdtException)):
                    check(tree, meta, Parser, args.usb3, venus=True)
        soc = "/soc@0/"
        fdt = libfdt.Fdt(original)
        tlmm = fdt.get_phandle(fdt.path_offset(soc + "pinctrl@3400000"))
        uart = fdt.path_offset(soc + "serial@c171000")
        for node, prop, bad, error in (
                ("/", "qcom,board-id", struct.pack(">II", 8, 14), "board-id"),
                (soc + "gpu@5000000", "compatible", b"qcom,adreno\0", "adreno-540"),
                (soc + "spi@c179000", "dmas", bytes(fdt.getprop(uart, "dmas")), "conflict"),
                ("/regulator-panel-vci", "gpio", struct.pack(">III", tlmm, 45, 0), "conflict"),
                (soc + "pinctrl@3400000/jack-default-state", "pins", b"gpio65\0", "conflict"),
                (soc + "gpu@5000000/zap-shader", "memory-region",
                 bytes(fdt.getprop(fdt.path_offset(soc + "wifi@18800000"), "memory-region")),
                 "conflict"),
                (soc + "ufshc@1da4000", "status", b"disabled\0", "disabled"),
                (soc + "ufshc@1da4000", "interrupts", struct.pack(">III", 0, 265, 1),
                 "UFS interrupts"),
                (soc + "phy@1da7000", "resets", struct.pack(">II", tlmm, 0), "UFS resets"),
                (soc + "ufshc@1da4000", "clocks", bytes(fdt.getprop(uart, "clocks")),
                 "UFS clocks"),
                (soc + "usb@a8f8800/usb@a800000", "dr_mode", b"host\0", "peripheral"),
                (board["RPM"] + "l18", "regulator-max-microvolt", struct.pack(">I", 1),
                 "regulator-max-microvolt"),
                ("/reserved-memory/memory@8ca00000", "reg",
                 struct.pack(">QQ", 0x89a00000, 0x100000), "overlap")):
            with self.subTest(node=node, prop=prop):
                tree = libfdt.Fdt(original)
                tree.resize(len(original) + 128)
                tree.setprop(tree.path_offset(node), prop, bad)
                with self.assertRaisesRegex(ValueError, error):
                    check(tree, meta, Parser, args.usb3, venus=args.venus)

    def firmware(self):
        for name in fw["REQUIRED"]:
            self.put("fw/" + name)
        # Synthetic header, inline hash, one relocated PT_LOAD and a BSS tail.
        data = bytearray(152)
        data[:6] = b"\x7fELF\x01\x01"
        struct.pack_into("<I", data, 28, 52)
        struct.pack_into("<HH", data, 42, 32, 3)
        struct.pack_into("<8I", data, 52, 0, 0, 0, 0, 148, 148, 0, 0)
        struct.pack_into("<8I", data, 84, 0, 148, 0, 0, 4, 4, 2 << 24, 0)
        struct.pack_into("<8I", data, 116, 1, 4096, 0, 0x5000, 4, 8, 1 << 27, 0)
        for name in fw["IMAGES"]:
            self.put("fw/" + name, data).with_suffix(".b02").write_bytes(b"test")
        return self.root / "fw"

    def test_firmware(self):
        root = self.firmware()
        lines = [f"{hashlib.sha256(p.read_bytes()).hexdigest()}  ./{p.relative_to(root)}\n"
                 for p in root.rglob("*") if p.is_file()]
        manifest = self.put("manifest", "".join(lines).encode())
        check = fw["check"]
        self.assertEqual(check(root, manifest), len(lines))
        self.put("fw/CM710X.bin", b"2")
        with self.assertRaisesRegex(ValueError, "digest"):
            check(root, manifest)
        zap = root / "qcom/monterey/a540_zap.mdt"
        data = bytearray(zap.read_bytes())
        struct.pack_into("<I", data, 136, 0x100001)
        zap.write_bytes(data)
        with self.assertRaisesRegex(ValueError, "reserved memory"):
            check(root, None)
        self.firmware()
        self.put("fw/adsp.b02", b"cut")
        with self.assertRaisesRegex(ValueError, "length"):
            check(root, None)
        (root / "adsp.b02").unlink()
        with self.assertRaisesRegex(ValueError, "missing"):
            check(root, None)

    def test_proximity(self):
        root = self.firmware()
        check = fw["check"]
        check(root, None)
        self.put("fw/PROX_PS_CANC", b"+65535\n")
        with self.assertRaisesRegex(ValueError, "incomplete proximity"):
            check(root, None)
        self.put("fw/PROX_PS_CAL_VERSION", b"255")
        self.put("fw/PROX_PS_THDL", b"0")
        self.put("fw/PROX_PS_THDH", b"000000000000001")
        check(root, None)
        for key, bad in (("CANC", b"65536"), ("CANC", b"1\0"), ("CANC", b"-1"),
                         ("CANC", b"0" * 16), ("CANC", b"1\n\n"), ("CAL_VERSION", b"256"),
                         ("THDL", b"1"), ("THDL", b"2")):
            with self.subTest(key=key, bad=bad):
                path = root / ("PROX_PS_" + key)
                original = path.read_bytes()
                path.write_bytes(bad)
                with self.assertRaisesRegex(ValueError, "proximity"):
                    check(root, None)
                path.write_bytes(original)

    def test_venus_firmware(self):
        root = self.firmware()
        check = fw["check"]
        with self.assertRaisesRegex(ValueError, "venus.mdt"):
            check(root, None, venus=True)
        image = root / "qcom/monterey/venus.mdt"
        data = bytearray((root / "adsp.mdt").read_bytes())
        image.write_bytes(data)
        with self.assertRaisesRegex(ValueError, "venus.b02"):
            check(root, None, venus=True)
        image.with_suffix(".b02").write_bytes(b"test")
        check(root, None, venus=True)
        struct.pack_into("<I", data, 136, 0x500001)
        image.write_bytes(data)
        with self.assertRaisesRegex(ValueError, "reserved memory"):
            check(root, None, venus=True)

    def test_deferred_radio(self):
        root = self.firmware()
        wireless = self.root / "wireless"
        for name in ("prepare", "qrtr", "start"):
            self.put("wireless/" + name).chmod(0o700)
        self.put("wireless/hci_uart.ko", b"\x7fELF\x02\x01" + bytes(10) + b"\x01\0\xb7\0")
        with self.assertRaisesRegex(ValueError, "installed system"):
            fw["check"](root, None, wireless)
        for name in fw["LATE"] | {"qcom/monterey/modem.b02"}:
            (root / name).unlink()
        fw["check"](root, None, wireless)
        fw["check"](root, None, early=True)
        with self.assertRaisesRegex(ValueError, "missing"):
            fw["check"](root, None)
        (root / "regulatory.db.p7s").unlink()
        with self.assertRaisesRegex(ValueError, "regulatory"):
            fw["check"](root, None, wireless)

    def test_system(self):
        for name in ("ttyGS0", "fb0", "syncboss0"):
            node = self.root / "dev" / name
            node.parent.mkdir(exist_ok=True)
            node.symlink_to("/dev/null")
        self.put("proc/1/comm", b"systemd")
        self.put("run/quest1-root", b"legacy")
        self.put("proc/mounts", b"overlay / overlay rw 0 0")
        for i in range(63):
            self.put(f"sys/class/block/sda{i}/ro")
        gadget = "sys/kernel/config/usb_gadget/g1/"
        self.put(gadget + "UDC", b"test")
        self.put("sys/class/udc/test/state", b"configured")
        for name in ("acm.GS0", "ncm.usb0"):
            target = self.root / gadget / "functions" / name
            target.mkdir(parents=True)
            link = self.root / gadget / "configs/c.1" / name
            link.parent.mkdir(parents=True, exist_ok=True)
            link.symlink_to(target)
        self.put("run/monterey/udhcpd.pid", b"10")
        self.put("proc/10/cmdline", b"busybox\0udhcpd\0-f\0")
        self.put("proc/net/fib_trie", b"|-- 192.168.77.1")
        self.put("sys/class/net/usb0/carrier")
        self.put("sys/class/graphics/fb0/vsync_event")
        self.put("sys/class/leds/lcd-backlight/brightness")
        self.put("sys/class/power_supply/battery/status", b"Charging")
        self.put("sys/class/power_supply/battery/capacity", b"77")
        for supply in ("usb", "dc"):
            self.put(f"sys/class/power_supply/{supply}/online")
        self.put("proc/asound/cards", b" 0 [Quest1]: msm8998-cm710x - Quest 1")
        self.assertEqual(abi["check"](self.root, False), [])
        self.put("sys/class/block/sda4/ro", b"0")
        self.put("sys/class/udc/test/state", b"not attached")
        self.put("proc/10/cmdline", b"sleep")
        self.put("proc/asound/cards", b" 0 [Quest1]: Monterey - Quest 1")
        errors = "\n".join(abi["check"](self.root, False))
        for reason in ("read-only", "configured", "DHCP", "holo-audio"):
            self.assertIn(reason, errors)

    def test_session(self):
        for name in ("binder", "hwbinder", "vndbinder", "kgsl-3d0", "ion", "dri/renderD128",
                     "snd/pcmC0D0p", "snd/pcmC0D0c"):
            node = self.root / "dev" / name
            node.parent.mkdir(exist_ok=True, parents=True)
            node.symlink_to("/dev/null")
        for key in ("min_freq", "max_freq", "available_frequencies"):
            self.put("sys/class/kgsl/kgsl-3d0/devfreq/" + key, b"257000024")
        for cpu in (0, 4):
            self.put(f"sys/devices/system/cpu/cpu{cpu}/cpufreq/scaling_max_freq", b"300000")
        self.assertEqual(abi["check"](self.root, True), [])
        (self.root / "dev/snd/pcmC0D0c").rename(self.root / "dev/snd/pcmC0D1c")
        self.put("sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies", b"257")
        errors = "\n".join(abi["check"](self.root, True))
        self.assertIn("pcmC0D0c", errors)
        self.assertIn("Hz table", errors)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("config", "fragment", "dtb", "reference"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--venus", action="store_true")
    parser.add_argument("--usb3", action="store_true")
    args = parser.parse_args()
    unittest.main(argv=[__file__], verbosity=2)
