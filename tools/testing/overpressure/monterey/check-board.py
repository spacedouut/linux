#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare a built RAM-test DTB with the sanitized 4.4 reference."""
import argparse
import struct
import subprocess
import sys
from pathlib import Path

import libfdt

ROOT = Path(__file__).resolve().parents[4]
REFERENCE = ROOT / "Documentation/arm64/qcom/monterey/live-fdt.dts"


def prop(tree, node, name):
    value = tree.getprop(node, name, quiet=(libfdt.NOTFOUND,))
    return None if value == -libfdt.NOTFOUND else value


def ranges(tree):
    parent = tree.path_offset("/reserved-memory")
    if (tree.getprop(parent, "#address-cells").as_uint32(),
            tree.getprop(parent, "#size-cells").as_uint32()) != (2, 2):
        sys.exit("Expected 64-bit reserved memory ranges")

    node = tree.first_subnode(parent)
    while node >= 0:
        reg = prop(tree, node, "reg")
        if reg is not None and prop(tree, node, "status") != b"disabled\0":
            for base, size in struct.iter_unpack(">QQ", reg):
                yield base, base + size, tree.get_name(node)
        node = tree.next_subnode(node, quiet=(libfdt.NOTFOUND,))


def check_memory(reference, board):
    actual = sorted(ranges(board))
    for left, right in zip(actual, actual[1:]):
        if left[1] > right[0]:
            sys.exit(f"Overlapping reservations {left[2]} and {right[2]}")

    # One vendor range can span several adjacent Linux reservations.
    required = list(ranges(reference))
    for start, end, name in required:
        cursor = start
        for low, high, _ in actual:
            if low <= cursor < high:
                cursor = high
        if cursor < end:
            sys.exit(f"{name} is unprotected at {cursor:#x}")
    print(f"All {len(required)} fixed 4.4 memory ranges covered without overlaps")


def check_audio(board, enabled, fastrpc):
    adsp = board.path_offset("/soc@0/remoteproc@17300000")
    iommu = board.path_offset("/soc@0/iommu@5100000")
    expected = b"okay\0" if enabled or fastrpc else b"disabled\0"
    if prop(board, adsp, "status") != expected or prop(board, iommu, "status") != expected:
        sys.exit("Unexpected audio processor state")
    rpc = board.path_offset("/soc@0/remoteproc@17300000/glink-edge/fastrpc", quiet=(libfdt.NOTFOUND,))
    if (rpc >= 0) != fastrpc:
        sys.exit("Unexpected FastRPC device")
    if not enabled and not fastrpc:
        return

    region = board.node_offset_by_phandle(board.getprop(adsp, "memory-region").as_uint32())
    if board.getprop(region, "reg") != struct.pack(">QQ", 0x89a00000, 0x1a00000):
        sys.exit("Unexpected audio firmware memory")
    if fastrpc:
        if (prop(board, adsp, "firmware-name") != b"qcom/monterey/adsp.mdt\0"
                or prop(board, rpc, "label") != b"adsp\0"
                or prop(board, rpc, "qcom,glink-channels") != b"fastrpcglink-apps-dsp\0"
                or prop(board, rpc, "qcom,non-secure-domain") is not None):
            sys.exit("Expected the secure Quest ADSP channel")
        ids = []
        bank = board.first_subnode(rpc)
        while bank >= 0:
            sid = board.getprop(bank, "reg").as_uint32()
            if (prop(board, bank, "iommus") != struct.pack(">II", board.get_phandle(iommu), sid)
                    or prop(board, bank, "dma-coherent") is None):
                sys.exit(f"Wrong FastRPC mapping for stream {sid}")
            ids.append(sid)
            bank = board.next_subnode(bank, quiet=(libfdt.NOTFOUND,))
        if ids != [8, 9, 10, 11, 5, 6, 7]:
            sys.exit("Unexpected FastRPC session order")
        print("Secure ADSP channel and seven FastRPC streams match Monterey")
        return

    codec = board.path_offset("/soc@0/spi@c179000/audio-codec@0")
    control = board.path_offset("/soc@0/i2c@c1b6000/audio-codec@2c")
    if board.getprop(codec, "cmedia,control") != board.getprop(control, "phandle"):
        sys.exit("Wrong CM7104 control bus")
    for name, pin, polarity in (("speaker", 54, 0), ("headphone", 51, 0),
                                ("reset", 64, 1), ("enable", 53, 0)):
        if struct.unpack(">III", board.getprop(codec, name + "-gpios"))[1:] != (pin, polarity):
            sys.exit(f"Unexpected CM7104 {name} pin")
    sound = board.path_offset("/sound")
    tlmm = board.get_phandle(board.path_offset("/soc@0/pinctrl@3400000"))
    if prop(board, sound, "hp-det-gpios") != struct.pack(">6I", tlmm, 43, 1, tlmm, 44, 1):
        sys.exit("Unexpected headphone detectors")
    for link, port, line in (("speaker", 16, 1), ("mic", 17, 0)):
        cpu = board.path_offset(f"/sound/{link}-dai-link/cpu")
        handle, dai = struct.unpack(">II", board.getprop(cpu, "sound-dai"))
        node = board.subnode_offset(board.node_offset_by_phandle(handle), f"dai@{port:x}")
        if dai != port or board.getprop(node, "qcom,sd-lines").as_uint32() != line:
            sys.exit(f"Unexpected {link} data line")
    print("Audio memory, codec, MI2S lines and both jack detectors match the PVT board")


def check_syncboss(board, enabled, audio):
    spi = board.path_offset("/soc@0/spi@c1ba000")
    expected = b"okay\0" if enabled else b"disabled\0"
    if prop(board, spi, "status") != expected:
        sys.exit("Unexpected SPI 12 state")
    if not enabled:
        return
    hub = board.subnode_offset(spi, "sensor-hub@0")
    pins = board.path_offset("/soc@0/pinctrl@3400000")
    if prop(board, pins, "gpio-reserved-ranges") != struct.pack(">II", 0, 4):
        sys.exit("SyncBoss needs GPIOs 81-84 available to SPI 12")
    if (board.getprop(hub, "compatible").as_str() != "oculus,monterey-syncboss"
            or board.getprop(hub, "reg").as_uint32() != 0
            or board.getprop(hub, "spi-max-frequency").as_uint32() != 8000000
            or prop(board, hub, "spi-cpol") != b"" or prop(board, hub, "spi-cpha") != b""):
        sys.exit("Unexpected SyncBoss SPI configuration")
    tlmm = board.get_phandle(board.path_offset("/soc@0/pinctrl@3400000"))
    for name, gpio, polarity in (("reset", 126, 1), ("ready", 119, 0)):
        if prop(board, hub, name + "-gpios") != struct.pack(">III", tlmm, gpio, polarity):
            sys.exit(f"Incorrect SyncBoss {name} pin")
    rail = board.path_offset("/remoteproc/glink-edge/rpm-requests/regulators-0/l28")
    if (board.getprop(hub, "vdd-supply").as_uint32() != board.get_phandle(rail)
            or any(board.getprop(rail, f"regulator-{limit}-microvolt").as_uint32() != 1808000
                   for limit in ("min", "max"))):
        sys.exit("SyncBoss needs L28 at 1.808 V")
    if audio:
        codec = board.path_offset("/soc@0/spi@c179000/audio-codec@0")
        if board.getprop(hub, "vdd-supply") != board.getprop(codec, "amic-supply"):
            sys.exit("SyncBoss must share L28 with the microphone")
    print("SyncBoss SPI mode, pins and shared supply match Monterey")


def check_cameras(reference, board, enabled, panels):
    path = "/soc@0/spi@c1ba000/sensor-hub@0/camera-array"
    node = board.path_offset(path, quiet=(libfdt.NOTFOUND,))
    if (node >= 0) != enabled:
        sys.exit("Unexpected camera array state")
    if not enabled:
        return
    mmcc = board.get_phandle(board.path_offset("/soc@0/clock-controller@c8c0000"))
    pins = board.path_offset("/soc@0/pinctrl@3400000/tracking-camera-default-state")
    if board.getprop(node, "pinctrl-0").as_uint32() != board.get_phandle(pins):
        sys.exit("Missing camera pin configuration")
    for name, pin_prop, mux in (("mclk", "gpios", "cam_mclk"), ("pwdn", "pwdn-gpios", "gpio")):
        config = board.subnode_offset(pins, f"{name}-pins")
        if board.getprop(config, "function").as_str() != mux:
            sys.exit(f"Incorrect camera {name} mux")
        if name == "pwdn" and prop(board, config, "input-enable") != b"":
            sys.exit("Camera powerdown pins must remain inputs")
        expected = []
        for i in range(4):
            old = reference.path_offset(f"/soc/qcom,cci@ca0c000/oculus,camera@{i}")
            gpio = struct.unpack(">III", reference.getprop(old, pin_prop))[1]
            expected.append(f"gpio{gpio}")
        if board.getprop(config, "pins").as_stringlist() != expected:
            sys.exit(f"Incorrect camera {name} pins")
    # CAMSS_MCLK0_CLK..3 and MCLK0_CLK_SRC..3 in the MSM8998 MMCC binding.
    clocks = b"".join(struct.pack(">II", mmcc, base + i) for base in (106, 39) for i in range(4))
    names = [f"mclk{i}{suffix}" for suffix in ("", "-src") for i in range(4)]
    if (prop(board, node, "clocks") != clocks
            or board.getprop(node, "clock-names").as_stringlist() != names):
        sys.exit("Expected four camera clock outputs and their sources")
    for supply, rail, uv in (("dovdd", "s4", 1800000), ("avdd", "l22", 2864000),
                             ("dvdd", "l14", 1880000)):
        reg = board.path_offset("/remoteproc/glink-edge/rpm-requests/regulators-0/" + rail)
        if board.getprop(node, f"{supply}-supply").as_uint32() != board.get_phandle(reg):
            sys.exit(f"Incorrect {supply} supply")
        for limit in ("min", "max"):
            if board.getprop(reg, f"regulator-{limit}-microvolt").as_uint32() != uv:
                sys.exit(f"Incorrect {rail} voltage")
        if rail in ("l14", "l22") and prop(board, reg, "regulator-allow-set-load") != b"":
            sys.exit(f"Missing load control for {rail}")
        if rail == "l14" and not panels:
            old = reference.path_offset("/soc/qcom,cci@ca0c000/oculus,camera@0")
            shared = reference.node_offset_by_phandle(
                reference.getprop(old, "cam_vdig-supply").as_uint32())
            load = reference.getprop(shared, "qcom,proxy-consumer-current")
            if (prop(board, reg, "regulator-always-on") != b""
                    or prop(board, reg, "regulator-system-load") != load):
                sys.exit("Keep the boot display supply and its load request on")
    print("All four camera clocks, input pins and supplies match Monterey")


def check_radios(reference, board, enabled):
    soc = "/soc@0/"
    uart = board.path_offset(soc + "serial@c171000")
    wifi = board.path_offset(soc + "wifi@18800000")
    mss = board.path_offset(soc + "remoteproc@4080000")
    for node in (uart, wifi, mss):
        if prop(board, node, "status") != (b"okay\0" if enabled else b"disabled\0"):
            sys.exit(f"Unexpected radio state for {board.get_name(node)}")
    if not enabled:
        return

    bt = board.subnode_offset(uart, "bluetooth")
    if (board.getprop(bt, "compatible").as_str() != "qcom,wcn3990-bt"
            or board.getprop(bt, "clocks") != board.getprop(wifi, "clocks")):
        sys.exit("Check WCN3990 type and shared RF clock")
    for bt_rail, wifi_rail in (("vddxo", "vdd-1.8-xo"), ("vddrf", "vdd-1.3-rfa"),
                               ("vddch0", "vdd-3.3-ch0")):
        if board.getprop(bt, bt_rail + "-supply") != board.getprop(wifi, wifi_rail + "-supply"):
            sys.exit(f"Bluetooth and Wi-Fi must share {bt_rail}")
    old = reference.path_offset("/soc/qcom,icnss@18800000")
    msa_size = reference.getprop(old, "qcom,wlan-msa-memory").as_uint32()
    for node, base, size in ((wifi, 0x95700000, msa_size),
                             (board.subnode_offset(mss, "mba"), 0x8b900000, 0x200000),
                             (board.subnode_offset(mss, "mpss"), 0x8cc00000, 0x3000000)):
        region = board.node_offset_by_phandle(board.getprop(node, "memory-region").as_uint32())
        if prop(board, region, "reg") != struct.pack(">QQ", base, size) or prop(board, region, "no-map") != b"":
            sys.exit(f"Unexpected radio reservation for {board.get_name(node)}")
    print("WCN3990 shared supplies, RF clock and firmware reservations checked")


def check_gpu(reference, board, enabled):
    gpu = board.path_offset("/soc@0/gpu@5000000")
    if prop(board, gpu, "status") != (b"okay\0" if enabled else b"disabled\0"):
        sys.exit("Unexpected GPU state")
    if not enabled:
        return
    zap = board.path_offset("/soc@0/gpu@5000000/zap-shader")
    region = board.node_offset_by_phandle(board.getprop(zap, "memory-region").as_uint32())
    if (prop(board, region, "reg") != struct.pack(">QQ", 0xfcc00000, 0x2000)
            or prop(board, region, "no-map") != b""
            or prop(board, zap, "firmware-name") != b"qcom/monterey/a540_zap.mdt\0"):
        sys.exit("Unexpected A540 firmware location")
    table = board.node_offset_by_phandle(board.getprop(gpu, "operating-points-v2").as_uint32())
    stock = reference.path_offset("/soc/qcom,gfxcc@5065000")
    data = reference.getprop(stock, "qcom,gfxfreq-speedbin0")
    expected = list(struct.iter_unpack(">III", data))[1:]
    actual = []
    opp = board.first_subnode(table)
    while opp >= 0:
        hz = board.getprop(opp, "opp-hz").as_uint64()
        levels = [board.getprop(board.node_offset_by_phandle(handle), "opp-level").as_uint32()
                  for handle in struct.unpack(">II", board.getprop(opp, "required-opps"))]
        if (board.getprop(opp, "opp-supported-hw").as_uint32() != 0xff
                or prop(board, opp, "opp-level") is not None):
            sys.exit(f"Unexpected GPU speed mask or level at {hz} Hz")
        actual.append((hz, *levels))
        opp = board.next_subnode(opp, quiet=(libfdt.NOTFOUND,))
    # The PLL rounds several of the reference rates up by less than 100 Hz.
    if len(actual) != 8 or len(expected) != 8 or any(
            not 0 <= hz - ref < 100 or (gfx, mx) != (v, m)
            for (hz, gfx, mx), (ref, v, m) in zip(sorted(actual), expected)):
        sys.exit("GPU rates or voltage levels differ from the reference")
    cc = board.path_offset("/soc@0/clock-controller@5065000")
    cpr = board.path_offset("/soc@0/power-controller@5061000")
    supply = board.getprop(cc, "vdd-gfx-supply")
    rail = board.node_offset_by_phandle(supply.as_uint32())
    if (board.get_path(rail) != "/soc@0/spmi@800f000/pmic@5/regulators/s1"
            or board.getprop(cpr, "vdd-supply") != supply
            or board.getprop(rail, "regulator-min-microvolt").as_uint32() != 524000
            or board.getprop(rail, "regulator-max-microvolt").as_uint32() != 1052000):
        sys.exit("Unexpected GPU supply")
    for side in ("top", "bottom"):
        zone = f"/thermal-zones/gpu-{side}-thermal"
        trip = board.path_offset(zone + "/trips/throttle-trip")
        link = board.path_offset(zone + "/cooling-maps/map1")
        if (board.getprop(trip, "temperature").as_uint32() != 75000
                or board.getprop(trip, "hysteresis").as_uint32() != 2000
                or board.getprop(trip, "type").as_str() != "passive"
                or board.getprop(link, "trip").as_uint32() != board.get_phandle(trip)
                or struct.unpack(">III", board.getprop(link, "cooling-device"))
                != (board.get_phandle(gpu), 0, 0xffffffff)):
            sys.exit(f"Missing GPU throttling for {side} sensor")
    print("Adreno 540, eight stock speed and voltage levels, two thermal limits")


def check_display(board, panels):
    # The original USB-only images predate the optional supply node.
    display = board.path_offset("/soc@0/display-subsystem@c900000")
    expected = b"okay\0" if panels else b"disabled\0"
    if prop(board, display, "status") != expected:
        sys.exit("Unexpected display controller state")
    node = board.path_offset("/regulator-oled-avdd", quiet=(libfdt.NOTFOUND,))
    if node == -libfdt.NOTFOUND and not panels:
        return
    if node < 0 or prop(board, node, "status") != expected:
        sys.exit("Unexpected OLED supply state")

    tlmm = board.get_phandle(board.path_offset("/soc@0/pinctrl@3400000"))
    pmi = board.get_phandle(board.path_offset("/soc@0/spmi@800f000/pmic@2/gpio@c000"))
    # The 4.4 driver inverted the PMI signal in software. The 7.2 GPIO
    # descriptor handles the inversion through the active-low flag.
    for key, cells in {
        "request-gpios": [tlmm, 5, 0, tlmm, 133, 0],
        "pmi-en-gpios": [pmi, 1, 1],
        "avdd-en-gpios": [tlmm, 25, 0],
    }.items():
        if prop(board, node, key) != struct.pack(f">{len(cells)}I", *cells):
            sys.exit(f"Incorrect OLED wiring for {key}")
    if not panels:
        print("OLED wiring matches, panel supply disabled")
        return

    def check(path, key, *cells):
        if prop(board, board.path_offset(path), key) != struct.pack(f">{len(cells)}I", *cells):
            sys.exit(f"Wrong {key} on {path}")

    def handle(path):
        return board.get_phandle(board.path_offset(path))

    mdss = "/soc@0/display-subsystem@c900000"
    splash = "/reserved-memory/memory@9d400000"
    check(splash, "reg", 0, 0x9d400000, 0, 0x2400000)
    if prop(board, board.path_offset(splash), "iommu-addresses") is not None:
        sys.exit("Cannot map the boot picture before deferred display attachment")
    check(mdss, "iommu-defer-attach")
    check(mdss, "resets", handle("/soc@0/clock-controller@c8c0000"), 5)

    rpm = "/remoteproc/glink-edge/rpm-requests/"
    pmic = rpm + "regulators-0/"
    check(pmic + "l14", "regulator-boot-on")
    check(pmic + "l14", "regulator-allow-set-load")
    l14 = board.path_offset(pmic + "l14")
    for key in ("regulator-system-load", "regulator-always-on"):
        if prop(board, l14, key) is not None:
            sys.exit("Native panels must own the display load after handoff")
    for name, pin, voltage in (("vddio", 35, 1800000), ("vci", 36, 3300000)):
        rail = "/regulator-oled-" + name
        check(rail, "gpio", tlmm, pin, 0)
        check(rail, "vin-supply", handle(rpm + "regulators-1/bob"))
        for limit in ("min", "max"):
            check(rail, f"regulator-{limit}-microvolt", voltage)
            check(pmic + "l14", f"regulator-{limit}-microvolt", 1880000)
    for port, base in enumerate((0xc994000, 0xc996000)):
        bus = mdss + "/"
        host = bus + f"dsi@{base:x}"
        phy = bus + f"phy@{base + 0x400:x}"
        panel = host + "/panel@0"
        for path in (host, phy):
            if board.getprop(board.path_offset(path), "status").as_str() != "okay":
                sys.exit(f"Disabled display path {path}")
        if board.getprop(board.path_offset(panel), "compatible").as_str() != "samsung,lightman":
            sys.exit("Wrong panel")
        check(host, "vdd-supply", handle(pmic + "l1"))
        check(host, "vdda-supply", handle(pmic + "l2"))
        check(phy, "vdds-supply", handle(pmic + "l1"))
        check(panel, "reset-gpios", tlmm, 8 + port, 1)
        check(panel, "vdd-supply", handle(pmic + "l14"))
        for name in ("avdd", "vddio", "vci"):
            check(panel, name + "-supply", handle("/regulator-oled-" + name))
        source = host + "/ports/port@1/endpoint"
        sink = panel + "/port/endpoint"
        check(source, "data-lanes", 0, 1, 2, 3)
        check(source, "remote-endpoint", handle(sink))
        check(sink, "remote-endpoint", handle(source))
    print("Both Samsung panels, DSI links, supplies and reset lines match")


def check_ipd(reference, board):
    old = reference.path_offset("/soc/qcom,spmi@800f000/qcom,pm8998@0/vadc@3100/chan@17")
    adc = board.path_offset("/soc@0/spmi@800f000/pmic@0/adc@3100")
    if (board.getprop(adc, "compatible").as_str() != "qcom,spmi-adc-rev2"
            or prop(board, adc, "status") not in (None, b"okay\0")):
        sys.exit("The IPD slider needs the PM8998 rev2 ADC")
    node = board.subnode_offset(adc, "channel@17")
    for name in ("reg", "label"):
        if prop(board, node, name) != reference.getprop(old, name):
            sys.exit(f"IPD slider {name} differs from 4.4")
    # The old binding used register codes for decimation and settling time.
    if (prop(board, node, "status") not in (None, b"okay\0")
            or prop(board, node, "qcom,ratiometric") is not None
            or prop(board, node, "qcom,pre-scaling") != struct.pack(">II", 1, 1)
            or prop(board, node, "qcom,decimation") != struct.pack(">I", 1024)
            or prop(board, node, "qcom,hw-settle-time") != struct.pack(">I", 200)
            or prop(board, node, "qcom,avg-samples") != struct.pack(">I", 1)):
        sys.exit("Unexpected IPD voltage scaling or sampling settings")

    # The 4.4 driver holds L18 on even when the codec is idle.
    stock = reference.path_offset("/soc/qcom,rpm-smd/rpm-regulator-ldoa18/regulator-l18")
    rpm = "/remoteproc/glink-edge/rpm-requests/"
    pmic = board.path_offset(rpm + "regulators-0")
    bob = board.get_phandle(board.path_offset(rpm + "regulators-1/bob"))
    rail = board.subnode_offset(pmic, "l18", quiet=(libfdt.NOTFOUND,))
    if (rail < 0 or prop(board, rail, "status") not in (None, b"okay\0")
            or prop(board, rail, "regulator-always-on") is None
            or prop(board, pmic, "vdd_l18_l22-supply") != struct.pack(">I", bob)):
        sys.exit("The IPD slider needs L18 powered from BOB even without audio")
    for name in ("regulator-min-microvolt", "regulator-max-microvolt"):
        if prop(board, rail, name) != reference.getprop(stock, name):
            sys.exit(f"IPD supply {name} differs from 4.4")
    print("IPD slider matches PM8998 channel 0x17 and L18 voltage on 4.4")


def check_buttons(reference, board):
    old_pmic = "/soc/qcom,spmi@800f000/qcom,pm8998@0"
    pmic = "/soc@0/spmi@800f000/pmic@0"
    old_up = reference.path_offset("/soc/gpio_keys/vol_up")
    up = board.path_offset("/gpio-keys/key-volume-up")
    gpios = board.getprop(up, "gpios")
    controller = board.node_offset_by_phandle(struct.unpack_from(">I", gpios)[0])
    if (controller != board.path_offset(pmic + "/gpio@c000")
            or gpios[4:] != reference.getprop(old_up, "gpios")[4:]):
        sys.exit("Volume Up must use the same PM8998 pin and polarity as 4.4")
    for key in ("linux,code", "debounce-interval"):
        if prop(board, up, key) != reference.getprop(old_up, key):
            sys.exit(f"Volume Up {key} differs from 4.4")

    for key, index in (("pwrkey", 1), ("resin", 2)):
        node = board.path_offset(f"{pmic}/pon@800/{key}")
        old = reference.path_offset(f"{old_pmic}/qcom,power-on@800/qcom,pon_{index}")
        if (prop(board, node, "status") not in (None, b"okay\0")
                or prop(board, node, "linux,code") != reference.getprop(old, "linux,code")):
            sys.exit(f"Check PM8998 {key} enable and key code")
    print("Volume and Power button mappings match 4.4")


def check_battery(board, charging):
    pmic = "/soc@0/spmi@800f000/pmic@2/"
    charger = board.path_offset(pmic + "charger@1000")
    if charging:
        gauge = board.path_offset(pmic + "battery@4000")
        adc = board.path_offset(pmic + "adc@4500")
        if (prop(board, charger, "status") != b"okay\0" or
                prop(board, charger, "compatible") != b"oculus,monterey-charger\0" or
                prop(board, charger, "reg") != struct.pack(">I", 0x1000) or
                prop(board, charger, "monitored-battery") != prop(board, gauge, "phandle") or
                prop(board, charger, "io-channel-names") != b"batt-id\0" or
                prop(board, charger, "io-channels") != struct.pack(">II", board.get_phandle(adc), 0)):
            sys.exit("Unexpected Monterey charger or battery ID wiring")
    elif prop(board, charger, "status") != b"disabled\0":
        sys.exit("Charger control enabled in the read-only battery test")
    # Earlier images have no fuel gauge.
    gauge = board.path_offset(pmic + "battery@4000", quiet=(libfdt.NOTFOUND,))
    if gauge == -libfdt.NOTFOUND:
        return
    if (prop(board, gauge, "compatible") != b"qcom,pmi8998-fg\0" or
            prop(board, gauge, "reg") != struct.pack(">II", 0x4000, 0x4100) or
            prop(board, gauge, "status") not in (None, b"okay\0")):
        sys.exit("Unexpected PMI8998 fuel gauge configuration")
    print("Monterey charger and gauge match" if charging else
          "Battery gauge registers match, charger control disabled")


def check_fan(board):
    fan = board.path_offset("/pwm-fan", quiet=(libfdt.NOTFOUND,))
    if fan == -libfdt.NOTFOUND:
        return  # Images from before the fan was connected.
    if (prop(board, fan, "fan-failsafe-rpm") is None and
            prop(board, fan, "cooling-levels") == struct.pack(">3I", 0, 120, 255)):
        return  # Original manual and shell-controlled images.

    def expect(node, name, *values):
        if prop(board, node, name) != struct.pack(f">{len(values)}I", *values):
            sys.exit(f"Wrong {name} on {board.get_name(node)}")

    expect(fan, "fan-failsafe-rpm", 1000)
    expect(fan, "cooling-levels", 120, 255)
    expect(fan, "pulses-per-revolution", 2)
    first = board.get_phandle(board.path_offset("/soc@0/thermal@10ab000"))
    second = board.get_phandle(board.path_offset("/soc@0/thermal@10ae000"))
    gauge = board.path_offset("/soc@0/spmi@800f000/pmic@2/battery@4000")
    expect(gauge, "#thermal-sensor-cells", 0)
    sensors = {
        "cpu0": (first, 1), "cpu4": (first, 7),
        "gpu-bottom": (first, 12), "gpu-top": (first, 13),
        "mem": (second, 2), "battery": (board.get_phandle(gauge),),
    }
    for name, sensor in sensors.items():
        path = f"/thermal-zones/{name}-thermal"
        zone = board.path_offset(path)
        expect(zone, "thermal-sensors", *sensor)
        expect(zone, "polling-delay", 1000)
        trip = board.path_offset(path + "/trips/fan-trip")
        if prop(board, trip, "type") != b"active\0":
            sys.exit(f"No active cooling trip for {name}")
        expect(trip, "temperature", 48000 if name == "battery" else 85000)
        expect(trip, "hysteresis", 2000 if name == "battery" else 1000)
        index = 1 if name.startswith("cpu") else 0
        link = board.path_offset(f"{path}/cooling-maps/map{index}")
        expect(link, "trip", board.get_phandle(trip))
        expect(link, "cooling-device", board.get_phandle(fan), 0, 1)
    print("All six temperature sensors control the always-on fan")


def check_cpu_speeds(reference, board):
    # Earlier test images let the bootloader choose the CPU clocks.
    controller = board.path_offset("/soc@0/cpufreq@179c1000", quiet=(libfdt.NOTFOUND,))
    if controller == -libfdt.NOTFOUND:
        return
    old = reference.path_offset("/soc/qcom,cpu-clock-8998@179c0000")
    for cpu, cluster in ((0, "pwrcl"), (4, "perfcl")):
        table = board.path_offset(f"/opp-table-cpu{cpu}")
        entries = []
        node = board.first_subnode(table)
        while node >= 0:
            hz = board.getprop(node, "opp-hz").as_uint64()
            mask = board.getprop(node, "opp-supported-hw").as_uint32()
            level = board.getprop(node, "required-opps").as_uint32()
            corner = board.node_offset_by_phandle(level)
            entries.append((hz, board.getprop(corner, "opp-level").as_uint32(), mask))
            node = board.next_subnode(node, quiet=(libfdt.NOTFOUND,))

        for speed_bin in range(4):
            # The efficiency cluster shares a single table across all bins.
            key = f"qcom,{cluster}-speedbin{speed_bin if cpu else 0}-v0"
            rows = struct.iter_unpack(">5I", reference.getprop(old, key))
            expected = [(hz, level) for hz, config, _, _, level in rows
                        if (config >> 16) & 7 == 4]
            actual = sorted((hz, level) for hz, level, mask in entries
                            if mask & (1 << speed_bin))
            if actual != expected or not actual:
                sys.exit(f"CPU{cpu} frequencies or voltage levels differ from {key}")
    print("Both CPU groups match all four 4.4 speed bins, excluding single-core boost")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dtb", type=Path)
    parser.add_argument("--pvt-sdc", action="store_true",
                        help="expect Samsung PVT instead of PVT B")
    parser.add_argument("--panels", action="store_true", help="expect native Samsung display")
    parser.add_argument("--gpu", action="store_true", help="expect native Adreno 540")
    parser.add_argument("--radios", action="store_true", help="expect the Samsung PVT WCN3990 test")
    parser.add_argument("--charging", action="store_true", help="expect the PVT charger board")
    parser.add_argument("--audio", action="store_true", help="expect Samsung PVT audio")
    parser.add_argument("--sensors", action="store_true", help="expect SyncBoss on the audio board")
    parser.add_argument("--reader", action="store_true", help="standalone read-only system test")
    parser.add_argument("--cameras", action="store_true", help="expect SyncBoss tracking cameras")
    parser.add_argument("--pvt-b-vr", action="store_true",
                        help="expect Samsung PVT B with storage, panels and SyncBoss")
    parser.add_argument("--fastrpc", action="store_true", help="expect the PVT B VR GPU board with ADSP")
    args = parser.parse_args()
    if args.fastrpc and not (args.pvt_b_vr and args.gpu):
        parser.error("--fastrpc requires --pvt-b-vr --gpu")
    if args.pvt_b_vr and any(value for key, value in vars(args).items()
                             if key not in ("pvt_b_vr", "dtb", "gpu", "fastrpc")):
        parser.error("--pvt-b-vr selects a complete board")
    if args.charging and (not args.pvt_sdc or args.audio or args.panels or args.radios or args.reader):
        parser.error("Charging requires the standalone PVT charger board")
    if args.cameras and not args.sensors:
        parser.error("Cameras require SyncBoss")
    if args.reader and (args.panels or args.radios or args.audio):
        parser.error("The system reader needs a standalone Samsung board")
    if args.sensors and not args.audio:
        parser.error("SyncBoss requires the audio test board")
    if args.audio and (not args.pvt_sdc or args.radios or (args.panels and not args.cameras)):
        parser.error("Audio needs the PVT audio, sensor or camera board")
    if args.radios and (not args.pvt_sdc or args.panels):
        parser.error("Radio tests require the standalone --pvt-sdc board")
    if args.gpu and not (args.panels or args.pvt_b_vr):
        parser.error("GPU tests require --panels or --pvt-b-vr")
    if args.panels and not args.pvt_sdc:
        parser.error("Native panel tests require --pvt-sdc")
    if args.pvt_b_vr:
        args.reader = args.panels = args.sensors = True
    reference = libfdt.Fdt(subprocess.check_output(
        ["dtc", "-q", "-I", "dts", "-O", "dtb", str(REFERENCE)]))
    board = libfdt.Fdt(args.dtb.read_bytes())
    if args.pvt_sdc:
        # vs1-pvt-sdc.dts uses the same reservations as vs1-pvt-b-sdc.dts.
        reference.setprop(0, "qcom,board-id", struct.pack(">II", 8, 0xe))
    for key in ("qcom,msm-id", "qcom,board-id"):
        if reference.getprop(0, key) != board.getprop(0, key):
            sys.exit(f"{key} differs from the selected board")
    check_memory(reference, board)
    check_audio(board, args.audio, args.fastrpc)
    check_syncboss(board, args.sensors, args.audio)
    check_cameras(reference, board, args.cameras, args.panels)
    check_radios(reference, board, args.radios)
    check_gpu(reference, board, args.gpu)
    check_display(board, args.panels)
    check_ipd(reference, board)
    check_buttons(reference, board)
    check_battery(board, args.charging)
    check_fan(board)
    check_cpu_speeds(reference, board)
    soc = "/soc@0/"
    expected = b"okay\0" if args.reader else b"disabled\0"
    for path in ("ufshc@1da4000", "phy@1da7000"):
        if prop(board, board.path_offset(soc + path), "status") != expected:
            sys.exit(f"Unexpected internal storage state at {path}")
    for path in ("usb@a8f8800", "usb@a8f8800/usb@a800000",
                 "phy@c010000", "phy@c012000"):
        node = board.path_offset(soc + path)
        if prop(board, node, "status") not in (None, b"okay\0"):
            sys.exit(f"USB disabled at {path}")
    dwc3 = board.path_offset(soc + "usb@a8f8800/usb@a800000")
    if board.getprop(dwc3, "dr_mode").as_str() != "peripheral":
        sys.exit("USB must be in peripheral mode")
    storage = "system reader" if args.reader else "storage disabled"
    print(f"Board IDs match, {storage}, USB in peripheral mode")


if __name__ == "__main__":
    main()
