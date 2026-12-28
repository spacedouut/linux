#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate the resolved PVT B SteamOS kernel config and flattened tree."""

import argparse
from pathlib import Path
import re
import runpy
import subprocess
import sys

import libfdt

HERE = Path(__file__).resolve().parent
BOARD = runpy.run_path(str(HERE / "check-board.py"))
SOC = "/soc@0/"
RPM = "/remoteproc/glink-edge/rpm-requests/regulators-0/"
TLMM = SOC + "pinctrl@3400000"
MISSING = (libfdt.NOTFOUND,)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def config(path):
    values = {}
    for line in path.read_text().splitlines():
        match = re.fullmatch(r"(?:# )?CONFIG_(\w+)(?:=(.+)| is not set)", line)
        if match:
            name, value = match.groups()
            require(name not in values, f"{path}: duplicate CONFIG_{name}")
            values[name] = value or "n"
    require(values, f"{path}: no kernel configuration")
    return values


def check_config(fragment, resolved, venus=False):
    expected = config(fragment)
    actual = config(resolved)
    # Also catch regressions if a requirement disappears from the fragment
    # or an inherited default changes. See Quest1-SteamOS bc10346afe36,
    # initrd/init and device/holo-{android-blobs,cpuset,perf}.sh.
    builtin = """
        ARM64 ARCH_QCOM BLK_DEV_INITRD RD_GZIP DEVTMPFS TMPFS PROC_FS SYSFS
        SCSI_UFS_QCOM PHY_QCOM_QMP_UFS BLK_DEV_SD EFI_PARTITION EXT4_FS
        BLK_DEV_LOOP VFAT_FS OVERLAY_FS TMPFS_POSIX_ACL TMPFS_XATTR FW_LOADER_USER_HELPER
        USB_DWC3_QCOM USB_DWC3_GADGET PHY_QCOM_QUSB2 CONFIGFS_FS
        USB_CONFIGFS_ACM USB_CONFIGFS_NCM UNIX98_PTYS NETDEVICES INET PACKET
        BINFMT_ELF BINFMT_SCRIPT FHANDLE EPOLL INOTIFY_USER SIGNALFD EVENTFD
        TIMERFD SECCOMP_FILTER CGROUPS CGROUP_PIDS MEMCG CGROUP_BPF CPUSETS_V1
        PROC_PID_CPUSET FAIR_GROUP_SCHED SWAP ZRAM_BACKEND_ZSTD USER_NS PID_NS
        IPC_NS NET_NS UTS_NS ARM64_LSE_EMULATION ANDROID_BINDER_IPC
        SECURITY_SELINUX DEFAULT_SECURITY_SELINUX
        DRM_MSM_MONTEREY_MDSS DRM_PANEL_SAMSUNG_LIGHTMAN DRM_MSM_A540_KGSL
        DRM_MSM_A540_PRIVATE_VM ARM_SMMU_QCOM SND_SOC_MONTEREY SND_PCM
        QCOM_Q6V5_PAS QCOM_Q6V5_MSS ATH10K_SNOC BT_HCIUART_QCA BT_HCIUART_SERDEV
        SYNCBOSS HIGH_RES_TIMERS IOMMU_DEFAULT_DMA_STRICT ARM_SMMU_DISABLE_BYPASS_BY_DEFAULT
        CFG80211_REQUIRE_SIGNED_REGDB
        INPUT_EVDEV INPUT_UINPUT KEYBOARD_GPIO INPUT_PM8941_PWRKEY
        BT_HIDP UHID HIDRAW HID_APPLE HID_MICROSOFT HID_PLAYSTATION PLAYSTATION_FF
        MONTEREY_THERMAL QCOM_PMI8998_BATT_INFO QCOM_SPMI_ADC5 SENSORS_PWM_FAN
    """
    if venus:
        builtin += " VIDEO_QCOM_VENUS VIDEO_DEV V4L2_MEM2MEM_DEV VIDEOBUF2_DMA_CONTIG"
    expected.update(dict.fromkeys(builtin.split(), "y"))
    expected.update(NR_CPUS="8", ANDROID_BINDER_DEVICES='"binder,hwbinder,vndbinder"',
                    CHARGER_QCOM_SMB2="n", MONTEREY_CHARGE_POLICY="n",
                    FRAMEBUFFER_CONSOLE="n", DRM_FBDEV_EMULATION="n")
    expected["BT_HCIUART"] = "m"  # Stage firmware before loading hci_uart.ko.
    errors = [f"CONFIG_{k} wants {v}, got {actual.get(k, 'unset')}"
              for k, v in expected.items() if actual.get(k, "n") != v]
    require(not errors, "\n".join(errors))
    print(f"{resolved.name}: {len(expected)} resolved settings passed")


def active(tree, node):
    while node >= 0:
        if not BOARD["enabled"](tree, node):
            return False
        if node == 0:
            return True
        node = tree.parent_offset(node)
    return False


def walk(tree, node):
    if BOARD["enabled"](tree, node):
        yield node
        child = tree.first_subnode(node, quiet=MISSING)
        while child >= 0:
            yield from walk(tree, child)
            child = tree.next_subnode(child, quiet=MISSING)


def check_resources(tree):
    owners = {}

    def claim(kind, provider, index, owner):
        key = (kind, tree.get_path(provider), index)
        other = owners.setdefault(key, owner)
        require(other == owner, f"{key}: conflict between {other} and {owner}")

    def resolve(handle):
        node = tree.node_offset_by_phandle(handle)
        require(active(tree, node), f"disabled provider {tree.get_path(node)}")
        return node

    for node in walk(tree, 0):
        path = tree.get_path(node)
        offset = tree.first_property_offset(node, quiet=MISSING)
        while offset >= 0:
            prop = tree.get_property_by_offset(offset)
            offset = tree.next_property_offset(offset, quiet=MISSING)
            name = prop.name
            if name == "reg" and path.startswith(SOC) and path.count("/") == 2:
                claim("MMIO", tree.parent_offset(node), prop.as_uint32_list()[0], path)
            elif name == "pinctrl-0":
                for handle in prop.as_uint32_list():
                    state = resolve(handle)
                    ctrl = tree.parent_offset(state)
                    for group in walk(tree, state):
                        pins = tree.getprop(group, "pins", quiet=MISSING)
                        if pins == -libfdt.NOTFOUND:
                            continue
                        for pin in pins.as_stringlist():
                            # TLMM sets safe output levels before the card probes.
                            owner = path
                            if (tree.get_path(state) == TLMM + "/amps-off-state"
                                    and path == TLMM and pin in ("gpio51", "gpio54")):
                                owner = "/sound"
                            claim("mux", ctrl, pin, tree.get_path(group))
                            claim("pin", ctrl, pin, owner)
            elif name in ("gpio", "gpios") or name.endswith("-gpios"):
                cells = prop.as_uint32_list()
                hog = tree.getprop(node, "gpio-hog", quiet=MISSING) == b""
                owner = "/gpio-keys" if path.startswith("/gpio-keys/") else path
                while cells:
                    ctrl = tree.parent_offset(node) if hog else resolve(cells.pop(0))
                    require(tree.getprop(ctrl, "#gpio-cells").as_uint32() == 2
                            and len(cells) >= 2, f"{path}: bad {name}")
                    pin = f"gpio{cells[0]}"
                    claim("pin", ctrl, pin, owner)
                    claim("gpio", ctrl, pin, path + ":" + name)
                    cells = cells[2:]
            elif name in ("dmas", "iommus"):
                cells = prop.as_uint32_list()
                require(cells and len(cells) % 2 == 0, f"{path}: bad {name}")
                for i in range(0, len(cells), 2):
                    ctrl = resolve(cells[i])
                    require(tree.getprop(ctrl, "#" + name[:-1] + "-cells").as_uint32() == 1,
                            f"{path}: unexpected {name} specifier")
                    claim(name, ctrl, cells[i + 1], f"{path}[{i // 2}]")
            elif name == "memory-region":
                for handle in prop.as_uint32_list():
                    claim(name, resolve(handle), 0, path)
            elif name.endswith("-supply"):
                resolve(prop.as_uint32())


def check_dt(tree, meta, parser, usb3=False, gpu_calibration=None, *, venus=False):
    def prop(path, key):
        node = tree.path_offset(path)
        require(active(tree, node), f"{path} disabled")
        return tree.getprop(node, key)

    def cells(path, key, expected):
        require(prop(path, key).as_uint32_list() == expected, f"{path}: wrong {key}")

    def link(path, key, target, *args):
        handle = tree.get_phandle(tree.path_offset(target))
        require(handle, f"{target}: missing phandle")
        cells(path, key, [handle, *args])

    cells("/", "qcom,board-id", [8, 0x0c])
    cells("/", "qcom,msm-id", [319, 0x20001])
    require(prop("/", "compatible").as_stringlist() ==
            ["oculus,monterey-pvt-b-sdc", "qcom,msm8998"], "wrong Samsung board")
    for key in ("qcom,board-id", "qcom,msm-id"):
        require(meta.getprop(0, key) == prop("/", key), f"wrong reference {key}")
    ranges = sorted(BOARD["reservations"](tree, require_nomap=True))
    last = 0
    for start, end in ranges:
        require(last <= start < end, f"invalid or overlapping reservation at {start:#x}")
        last = end
    expected = list(BOARD["reservations"](meta))
    require(len(expected) == 9, "expected nine 4.4 reservations")
    for start, end in expected + [(0x9d400000, 0x9fa00000)]:
        covered = sum(max(0, min(end, hi) - max(start, lo)) for lo, hi in ranges)
        require(covered == end - start, f"incomplete reservation at {start:#x}")

    check_resources(tree)
    BOARD["check_audio"](tree, parser, True)
    BOARD["check_panel_resets"](tree, parser, True)
    BOARD["check_display"](tree, parser)
    BOARD["check_bluetooth"](tree, parser, True)
    BOARD["check_wifi"](tree, parser, True, True)
    runpy.run_path(str(HERE / "check-syncboss.py"))["check"](tree, 0x0c, True)

    wrapper = SOC + "usb@a8f8800"
    core = wrapper + "/usb@a800000"
    usbphy = SOC + "phy@c012000"
    ufs = SOC + "ufshc@1da4000"
    ufsphy = SOC + "phy@1da7000"
    gpu = SOC + "gpu@5000000"
    zap = gpu + "/zap-shader"
    mss = SOC + "remoteproc@4080000"
    adsp = SOC + "remoteproc@17300000"
    codec = SOC + "spi@c179000/audio-codec@0"
    for path, driver in (
            (ufs, "qcom,msm8998-ufshc"), (ufsphy, "qcom,msm8998-qmp-ufs-phy"),
            (wrapper, "qcom,msm8998-dwc3"), (core, "snps,dwc3"),
            (usbphy, "qcom,msm8998-qusb2-phy"), (gpu, "qcom,adreno-540.1"),
            (SOC + "clock-controller@5065000", "qcom,msm8998-gpucc"),
            (SOC + "iommu@5040000", "qcom,adreno-smmu"),
            (mss, "qcom,msm8998-mss-pil"), (adsp, "qcom,msm8998-adsp-pas"),
            (SOC + "wifi@18800000", "qcom,wcn3990-wifi"),
            (SOC + "display-subsystem@c900000/dsi@c994000/panel@0", "samsung,lightman"),
            (codec, "cmedia,cm7104"), ("/sound", "oculus,monterey-sound"),
            (SOC + "spi@c1ba000/syncboss@0", "oculus,syncboss")):
        require(driver in prop(path, "compatible").as_stringlist(), f"{path}: need {driver}")

    require(prop(core, "dr_mode").as_str() == "peripheral", "expected USB peripheral")
    if usb3:
        ss = SOC + "phy@c010000"
        require(prop(core, "maximum-speed").as_str() == "super-speed"
                and prop(ss, "orientation-switch") == b"", "missing USB3 orientation support")
        link(core, "phys", usbphy, tree.get_phandle(tree.path_offset(ss)))
    else:
        require(prop(wrapper, "qcom,select-utmi-as-pipe-clk") == b""
                and prop(core, "maximum-speed").as_str() == "high-speed"
                and prop(core, "phy-names").as_stringlist() == ["usb2-phy"],
                "expected USB2 peripheral with UTMI clock")
        link(core, "phys", usbphy)
    for supply, rail in (("vdd", "l1"), ("vdda12", "l2"), ("vdda-pll", "l12"),
                         ("vdda-phy-dpdm", "l24")):
        link(usbphy, supply + "-supply", RPM + rail)
    BOARD["check_ufs_resources"](tree, parser)
    link(ufs, "phys", ufsphy)
    link(SOC + "display-subsystem@c900000/dsi@c994000/panel@0", "vdd-supply", RPM + "l14")
    for i in range(4):
        link(f"/camera-power-{i}", "cam_vdig-supply", RPM + "l14")
    link(codec, "avdd-supply", RPM + "l18")
    link(codec, "amic-supply", RPM + "l28")
    for rail, uv in (("l14", 1880000), ("l18", 3312000)):
        for bound in ("min", "max"):
            cells(RPM + rail, f"regulator-{bound}-microvolt", [uv])
    for rail in ("l1", "l2", "l14", "l18", "l28"):
        require(prop(RPM + rail, "regulator-allow-set-load") == b"", f"{rail} load voting")
    require(prop(RPM + "l14", "regulator-boot-on") == b"", "L14 panel boot vote")
    for rail in ("l18", "l26", "l28"):
        require(prop(RPM + rail, "regulator-always-on") == b"", f"{rail} must stay on")
    adc = SOC + "spmi@800f000/pmic@0/adc@3100/channel@17"
    cells(adc, "reg", [0x17])
    require(prop(adc, "label").as_str() == "ipd_sensor", "wrong IPD ADC label")
    link(gpu, "iommus", SOC + "iommu@5040000", 0)
    require(prop(zap, "firmware-name").as_str() == "qcom/monterey/a540_zap.mdt",
            "wrong signed A540 firmware path")
    video = SOC + "video-codec@cc00000"
    if venus:
        mmcc = SOC + "clock-controller@c8c0000"
        smmu = tree.get_phandle(tree.path_offset(SOC + "iommu@cd00000"))
        require(prop(video, "compatible").as_str() == "qcom,msm8998-venus", "wrong Venus")
        require(prop(video, "firmware-name").as_str() == "qcom/monterey/venus.mdt",
                "wrong Venus firmware")
        region = "/reserved-memory/memory@8b400000"
        link(video, "memory-region", region)
        cells(region, "reg", [0, 0x8b400000, 0, 0x500000])
        cells(video, "reg", [0xcc00000, 0xff000])
        cells(video, "interrupts", [0, 287, 4])
        streams = [0x400, 0x401, 0x40a, 0x407, 0x40e, 0x40f, 0x408, 0x409, 0x40b, 0x40c,
                   0x40d, 0x410, 0x421, 0x428, 0x429, 0x42b, 0x42c, 0x42d, 0x411, 0x431]
        cells(video, "iommus", [v for sid in streams for v in (smmu, sid)])
        # include/dt-bindings/clock/qcom,mmcc-msm8998.h
        clock = tree.get_phandle(tree.path_offset(mmcc))
        require(active(tree, tree.path_offset(mmcc)), "disabled MMCC")
        link(video, "power-domains", mmcc, 1)
        cells(video, "clocks", [clock, 56, clock, 57, clock, 58, clock, 59])
        require(prop(video, "clock-names").as_stringlist() == ["core", "iface", "bus", "mbus"],
                "wrong Venus clocks")
        # venus_firmware_init() selects direct reset even if this child is disabled.
        require(tree.subnode_offset(tree.path_offset(video), "video-firmware",
                                    quiet=MISSING) == -libfdt.NOTFOUND,
                "expected secure firmware loading")
        for index, role in enumerate(("decoder", "encoder")):
            child = video + "/video-" + role
            require(prop(child, "compatible").as_str() == "venus-" + role, "wrong Venus child")
            link(child, "power-domains", mmcc, 2 + index)
            link(child, "clocks", mmcc, 60 + index)
            require(prop(child, "clock-names").as_str() == "core", "wrong subcore clock")
            require(prop("/aliases", f"video{32 + index}").as_str() == child, "wrong video alias")
    for node in walk(tree, 0):
        if venus and tree.get_path(node) == video:
            continue
        if tree.get_name(node).startswith(("ipa@", "video-codec@")):
            raise ValueError(f"unexpected active {tree.get_path(node)}")
    require(tree.getprop(tree.path_offset(adsp), "firmware-name", quiet=MISSING) in
            (-libfdt.NOTFOUND, b"adsp.mdt\0"), "wrong ADSP firmware path")
    require(prop(mss, "firmware-name").as_stringlist() ==
            ["qcom/monterey/mba.mbn", "qcom/monterey/modem.mdt"], "wrong MSS firmware paths")
    for path, start, size in ((zap, 0x8ca00000, 0x100000), (adsp, 0x89a00000, 0x1a00000),
                              (mss + "/mba", 0x8b900000, 0x200000),
                              (mss + "/mpss", 0x8cc00000, 0x3000000),
                              (SOC + "wifi@18800000", 0x95700000, 0x100000)):
        region = f"/reserved-memory/memory@{start:x}"
        link(path, "memory-region", region)
        cells(region, "reg", [0, start, 0, size])

    table = gpu + "/opp-table"
    link(gpu, "operating-points-v2", table)
    opp = table + "/opp-257000000"
    rail = SOC + "spmi@800f000/pmic@5/regulators/s1"
    if gpu_calibration:
        # Recompute from the verified private capture, never from the generated DTSI.
        helper = runpy.run_path(str(HERE / "a540_opp.py"))
        rows = helper["levels"](meta, gpu_calibration)
        link(gpu, "vdd-supply", rail)
        link(gpu, "qcom,gfx-mem-acc-syscon", SOC + "syscon@1fc0000")
        cells(gpu, "#cooling-cells", [2])
        for side in ("bottom", "top"):
            zone = f"/thermal-zones/gpu-{side}-thermal"
            trip = zone + "/trips/gpu-passive"
            cooling = zone + "/cooling-maps/map2"
            require(prop(trip, "type").as_str() == "passive", f"{trip}: wrong trip type")
            cells(trip, "temperature", [70000])
            cells(trip, "hysteresis", [10000])
            link(cooling, "trip", trip)
            link(cooling, "cooling-device", gpu, 0, 0xffffffff)
        require(prop(rail, "regulator-always-on") == b"", "missing GFX hold")
        cells(rail, "regulator-enable-ramp-delay", [500])
        cells(rail, "regulator-min-microvolt", [rows[0][2]])
        cells(rail, "regulator-max-microvolt", [rows[-1][2]])
        require(len(list(walk(tree, tree.path_offset(table)))) == len(rows) + 1,
                "wrong calibrated A540 OPP count")
        for rate, level, uv in rows:
            node = table + "/" + helper["opp_name"](rate)
            require(prop(node, "opp-hz").as_uint64() == rate, "incorrect A540 PLL rate")
            cells(node, "opp-level", [level])
            cells(node, "opp-supported-hw", [0xff])
            cells(node, "opp-microvolt", [uv])
        return
    require(prop(opp, "opp-hz").as_uint64() == 257000024
            and len(list(walk(tree, tree.path_offset(table)))) == 2,
            "expected only the calibrated bring-up OPP")
    cells(opp, "opp-level", [128])  # RPM_SMD_LEVEL_SVS
    vote = prop(opp, "opp-microvolt").as_uint32()
    require(516000 <= vote <= 1052000 and prop(rail, "regulator-always-on") == b"",
            "invalid GFX rail")
    for bound in ("min", "max"):
        cells(rail, f"regulator-{bound}-microvolt", [vote])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, help="resolved Kbuild .config")
    parser.add_argument("--fragment", type=Path, default=HERE.parents[3] /
                        "arch/arm64/configs/monterey-integrated.config")
    parser.add_argument("--dtb", type=Path)
    parser.add_argument("--venus", action="store_true", help="require the optional Venus build")
    parser.add_argument("--usb3", action="store_true", help="require the optional Type-C tree")
    parser.add_argument("--reference", type=Path, help="4.4 vs1-pvt-b-sdc.dtb")
    parser.add_argument("--gpu-calibration", type=Path,
                        help="private evidence JSON for the separate seven-level GPU test")
    args = parser.parse_args()
    if args.gpu_calibration and not (args.config and args.dtb and args.reference):
        parser.error("GPU calibration requires the resolved config, DTB and live reference")
    if args.venus and not (args.dtb and args.config):
        parser.error("--venus requires both a DTB and configuration")
    if args.usb3 and not args.dtb:
        parser.error("--usb3 requires a DTB")
    if not (args.config or args.dtb) or bool(args.dtb) != bool(args.reference):
        parser.error("provide --config and/or both --dtb and --reference")
    try:
        if args.config:
            check_config(args.fragment, args.config, venus=args.venus)
            if args.gpu_calibration:
                actual = config(args.config)
                for key in ("PM", "PM_OPP", "DEVFREQ_THERMAL", "DEVFREQ_GOV_SIMPLE_ONDEMAND",
                            "QCOM_TSENS", "REGULATOR_QCOM_SPMI", "THERMAL_DEFAULT_GOV_STEP_WISE"):
                    require(actual.get(key) == "y", f"missing CONFIG_{key}")
        if args.dtb:
            check_dt(libfdt.Fdt(args.dtb.read_bytes()), libfdt.Fdt(args.reference.read_bytes()),
                     parser, args.usb3, args.gpu_calibration, venus=args.venus)
            options = ["--usb3"] if args.usb3 else []
            subprocess.run([sys.executable, HERE / "check-cooling.py", *options,
                            args.reference, args.dtb], check=True)
            print(f"{args.dtb.name}: integrated Quest A resources passed")
    except (ValueError, KeyError, TypeError, OSError, libfdt.FdtException, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
