#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Generate and evaluate Qualcomm DSDT client devices from downstream trees; requires dtc and ACPICA tools."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import zlib


TOP = Path(__file__).resolve().parents[1]
TOUCH = TOP / "tests/acpi/qcom-touchscreen.dts"
TOUCH_NODE = "/soc/geniqup@ac0000/spi@a90000/touchscreen@0"
BACKLIGHT = TOP / "tests/acpi/qcom-backlight.dts"
BACKLIGHT_BUS = "/soc/geniqup@8c0000/i2c@888000"
AMPLIFIER = TOP / "tests/acpi/qcom-amplifier.dts"
AMPLIFIER_BUS = "/soc/geniqup@8c0000/i2c@884000"
HANDHELD = TOP / "tests/acpi/qcom-handheld.dts"
USB_UCSI = TOP / "tests/acpi/qcom-usb-ucsi.dts"
USB_NODE = "/soc/usb@a600000"
MAILBOX = {"ACPI_DT_RESERVE_PAGE": "0x9ff00000"}
DISPATCH = TOP / "tests/acpi/dispatch-selftest.c"
DISPATCH_TREE = TOP / "tests/acpi/dispatch.dts"
WCN_KIWI = TOP / "tests/acpi/qcom-wcn-kiwi.dts"
WCN_KIWI_NODE = "/soc/qcom,cnss-kiwi@b0000000"
WCN_PEACH = TOP / "tests/acpi/qcom-wcn-peach.dts"
WCN_PEACH_GOLDEN = TOP / "tests/acpi/qcom-wcn-peach.golden"
PEP_METHODS = ("PEPH", "PPPM", "PPRR", "CTPM", "QPMX", "BPMX", "STND", "OPMD")
# The WCN7850 fixture's rails in QPMX order: supply, PEP resource, vreg type and
# the floor its qcom,<supply>-config gives. Its PMIC K antenna-share rail is not one.
KIWI_RAILS = (
    ("vdd-wlan", "SMPS5_F", 2, 932000),
    ("vdd-wlan-io", "LDO3_F", 1, 1800000),
    ("vdd-wlan-io12", "LDO2_F", 1, 1200000),
    ("vdd-wlan-aon", "SMPS4_D", 2, 976000),
    ("vdd-wlan-dig", "SMPS1_D", 2, 916000),
    ("vdd-wlan-rfa2", "SMPS7_I", 2, 1316000),
    ("vdd-wlan-rfa1", "SMPS3_G", 2, 1860000),
)
# A WCN7850 settles 100 ms after its enable line, as its PMU waits.
KIWI_POWER_UP_MS = 100
LIBFDT = ("fdt.c", "fdt_check.c", "fdt_ro.c", "fdt_strerror.c", "fdt_addresses.c", "fdt_rw.c", "fdt_wip.c")


def aml_object(lines):
    line = next(lines)
    if integer := re.fullmatch(r"\[Integer\] = ([0-9A-Fa-f]+)", line):
        return int(integer[1], 16)
    if string := re.fullmatch(r'\[String\] Length [0-9A-F]+ = "(.*)"', line):
        return string[1]
    if package := re.fullmatch(r"\[Package\] Contains (\d+) Elements?:", line):
        return [aml_object(lines) for _ in range(int(package[1]))]
    raise ValueError(f"unexpected AML object: {line}")


def evaluate(output, path):
    block = output.split(f"Evaluating {path}\n", 1)[1].split("\n\n", 1)[0]
    lines = block.splitlines()
    while lines and "Outstanding allocations" in lines[0]:
        lines.pop(0)
    header, body = (lines[0], "\n".join(lines[1:])) if lines else ("", "")
    if header.endswith("failed with status AE_NOT_FOUND"):
        return None
    if " returned object " not in header:
        raise ValueError(header)
    return aml_object(iter(line.strip() for line in body.splitlines()))


def aml_tree(lines):
    line = next(lines)
    if package := re.fullmatch(r"\[Package\] Contains ([0-9]+) Elements:", line):
        return [aml_tree(lines) for _ in range(int(package[1]))]
    return aml_object(iter((line,)))


def evaluate_tree(output, path):
    block = output.split(f"Evaluating {path}\n", 1)[1].split("\n\n", 1)[0]
    header, _, body = block.partition("\n")
    if " returned object " not in header:
        return None
    return aml_tree(line.strip() for line in body.splitlines() if line.strip())


def aml_methods(aml, names):
    """Each named method's AML, from its MethodOp through the end of its PkgLength."""
    methods = {}
    for name in names:
        found = []
        at = aml.find(name.encode())
        while at >= 0:
            for size in range(1, 5):
                start = at - 1 - size
                if start < 0 or aml[start] != 0x14 or (aml[start + 1] >> 6) + 1 != size:
                    continue
                lead = aml[start + 1]
                length = lead & 0x3f if size == 1 else lead & 0x0f
                for i in range(1, size):
                    length |= aml[start + 1 + i] << (4 + 8 * (i - 1))
                found.append(aml[start:start + 1 + length])
            at = aml.find(name.encode(), at + 1)
        if len(found) == 1:
            methods[name] = found[0]
    return methods


def method_digests(aml):
    return {name: f"{len(body)} {hashlib.sha256(body).hexdigest()}"
            for name, body in aml_methods(aml, PEP_METHODS).items()}


def fdtput(dtb, *arguments):
    subprocess.run(["fdtput", str(dtb), *arguments], check=True)


def phandle(dtb, path):
    return int(subprocess.check_output(["fdtget", "-t", "u", str(dtb), path, "phandle"], text=True))


def generate(source, directory, dtb, owner=None, camera_pep=False, environment=None):
    log = directory / "generate.log"
    env = os.environ | {"TMPDIR": str(directory)} | (environment or {})
    env.pop("ACPI_DT_CAMSS_PEP", None)
    if camera_pep:
        env["ACPI_DT_CAMSS_PEP"] = "1"
    if owner:
        env["ACPI_DT_EXTRA_SOURCE"] = str(owner)
    with log.open("w") as stream:
        subprocess.run(["bash", source / "utils/acpi-dt-dump.sh", dtb, directory],
                       cwd=source, env=env,
                       stdout=stream, stderr=subprocess.STDOUT, check=True)
    with (directory / "iasl.log").open("w") as stream:
        subprocess.run(["iasl", "-d", "DSDT.aml"], cwd=directory, stdout=stream, stderr=subprocess.STDOUT, check=True)
    return log.read_text(), (directory / "DSDT.dsl").read_text()


def device_block(dsl, name):
    match = re.search(rf"\n( +)Device \({name}\)\n\1\{{\n(.*?)\n\1\}}\n", dsl, re.S)
    return match[2] if match else None


def check(source, directory, dtb, expected, resources=None, warnings=(), absent=(), tables=(),
          verify=None, owner=None, camera_pep=False, steps=(), environment=None):
    log, dsl = generate(source, directory, dtb, owner, camera_pep, environment)
    paths = [f"\\_SB.{name}" for name in expected]
    commands = [f"evaluate \\_SB.{step}" for step in steps] + [f"evaluate {path}" for path in paths]
    output = subprocess.check_output(["acpiexec", "-di", "-b", "; ".join(commands),
                                      "DSDT.aml"], cwd=directory, text=True, stderr=subprocess.STDOUT)
    (directory / "evaluate.log").write_text(output)
    problems = []
    if verify:
        problems.extend(verify(dsl, log))
    for name, value in expected.items():
        actual = evaluate(output, f"\\_SB.{name}")
        if actual != value:
            problems.append(f"{name} is {actual!r}, expected {value!r}")
    for device, patterns in (resources or {}).items():
        block = device_block(dsl, device) or ""
        for pattern in patterns:
            if not re.search(pattern, block):
                problems.append(f"{device} has no resource matching {pattern!r}")
    for text in warnings:
        if not any(line.startswith("W ") and text in line for line in log.splitlines()):
            problems.append(f"no warning containing {text!r}")
    for text in absent:
        if any(line.startswith(("W ", "E ")) and text in line for line in log.splitlines()):
            problems.append(f"unexpected diagnostic containing {text!r}")
    for pattern in tables:
        if not re.search(pattern, dsl):
            problems.append(f"no table text matching {pattern!r}")
    problems += [f"compiler: {line}" for line in log.splitlines() if re.search(r"\b(warning|error):", line)]
    if problems:
        print(f"FAIL {directory.name}: " + "; ".join(problems))
        return 1
    print(f"PASS {directory.name}")
    return 0


class Cases:
    def __init__(self, source, output, fixture):
        self.source = source
        self.output = output
        self.base = output / f"{fixture.stem}.dtb"
        subprocess.run(["dtc", "-q", "-o", self.base, fixture], check=True)
        self.cases = []

    def add(self, name, edit, *arguments, **keywords):
        directory = self.output / name
        directory.mkdir(parents=True, exist_ok=True)
        dtb = directory / "fixture.dtb"
        shutil.copyfile(self.base, dtb)
        if edit:
            edit(dtb)
        self.cases.append((directory, dtb, arguments, keywords))

    def run_one(self, case):
        directory, dtb, arguments, keywords = case
        try:
            return check(self.source, directory, dtb, *arguments, **keywords)
        except subprocess.CalledProcessError as error:
            print(f"FAIL {directory.name}: {error}")
            return 1

    def run(self):
        """Each case compiles the generator, on one CPU, and shares nothing with the others."""
        with ThreadPoolExecutor(min(16, os.cpu_count() or 1)) as pool:
            return sum(pool.map(self.run_one, self.cases)), len(self.cases)


def touchscreen(source, output):
    cases = Cases(source, output, TOUCH)
    cases.add("nt36536", None, {"NTVT._HID": "CLFN0009", "NTVT.PWMM": 118, "NTVT.PHMM": 190},
              resources={"NTVT": (r'SpiSerialBusV2 \(0x0000,(?s:.*?)0x00989680,(?s:.*?)"\\\\_SB_\.SPI5"',
                                  r"GpioInt \(Edge, ActiveLow,(?s:.*?)0x00A2")})

    cases.add("spi-se4-clock", None, {"NTVT._HID": "CLFN0009"},
              absent=("which this table does not map",),
              tables=(r"Offset \(0x52008\),\s*\n\s*B000,\s*32", r"B000 \|= 0x04000000"))

    def unmapped_clock(dtb):
        fdtput(dtb, "-t", "u", "/soc/geniqup@ac0000/spi@a90000", "clocks",
               str(phandle(dtb, "/soc/clock-controller@100000")), "999")
    cases.add("spi-unmapped-clock", unmapped_clock, {"NTVT._HID": "CLFN0009"},
              warnings=("wants qcom,sm8750-gcc clock 999, which this table does not map",))

    def nt36532(dtb):
        fdtput(dtb, "-t", "s", TOUCH_NODE, "pinctrl-names", "default")
        fdtput(dtb, "-t", "u", TOUCH_NODE, "novatek,lcd_id-gpio", str(phandle(dtb, "/soc/pinctrl@f100000")), "50", "0")
    cases.add("nt36532", nt36532, {"NTVT._HID": "CLFN0001", "NTVT.PWMM": None, "NTVT.PHMM": None},
              resources={"NTVT": (r"GpioInt \(Edge, ActiveHigh,(?s:.*?)0x00A2",)})

    def tenths(dtb):
        for panel in ("/dsi-panels/panel-a", "/dsi-panels/panel-b"):
            timings = f"{panel}/qcom,mdss-dsi-display-timings"
            fdtput(dtb, "-c", timings)
            fdtput(dtb, "-c", f"{timings}/timing@0")
            fdtput(dtb, "-t", "u", f"{timings}/timing@0", "qcom,mdss-dsi-panel-width", "1600")
            fdtput(dtb, "-t", "u", f"{timings}/timing@0", "qcom,mdss-dsi-panel-height", "2136")
            fdtput(dtb, "-t", "u", panel, "qcom,dsi-ctrl-num", "0", "1")
            fdtput(dtb, "-t", "u", panel, "qcom,mdss-pan-physical-width-dimension", "2387")
            fdtput(dtb, "-t", "u", panel, "qcom,mdss-pan-physical-height-dimension", "1632")
    cases.add("nt36536-size-in-tenths", tenths, {"NTVT._HID": "CLFN0009", "NTVT.PWMM": 239, "NTVT.PHMM": 163})

    def disagree(dtb):
        fdtput(dtb, "-t", "u", "/dsi-panels/panel-b", "qcom,mdss-pan-physical-width-dimension", "120")
    cases.add("nt36536-panels-disagree", disagree, {"NTVT._HID": "CLFN0009", "NTVT.PWMM": None, "NTVT.PHMM": None},
              warnings=("no single panel size",))

    def unsized(dtb):
        fdtput(dtb, "-d", TOUCH_NODE, "panel")
    cases.add("nt36536-no-panel", unsized, {"NTVT._HID": "CLFN0009", "NTVT.PWMM": None, "NTVT.PHMM": None},
              warnings=("no single panel size",))

    def partly_sized(dtb):
        fdtput(dtb, "-d", "/dsi-panels/panel-b", "qcom,mdss-pan-physical-height-dimension")
    cases.add("nt36536-partly-sized-panels", partly_sized,
              {"NTVT._HID": "CLFN0009", "NTVT.PWMM": None, "NTVT.PHMM": None}, warnings=("no single panel size",))

    def dangling(dtb):
        fdtput(dtb, "-t", "u", TOUCH_NODE, "panel", str(phandle(dtb, "/dsi-panels/panel-a")), "57005")
    cases.add("nt36536-dangling-panel", dangling, {"NTVT._HID": "CLFN0009", "NTVT.PWMM": None, "NTVT.PHMM": None},
              warnings=("no single panel size",))
    return cases.run()


def backlight(source, output):
    cases = Cases(source, output, BACKLIGHT)
    cases.add("i2c-backlight", None, {"BKLT._HID": "CLFN0006", "BKLA._HID": "CLFN0008"},
              resources={"BKLT": (r'I2cSerialBusV2 \(0x0011,(?s:.*?)"\\\\_SB_\.I2C\d"',),
                         "BKLA": (r'I2cSerialBusV2 \(0x0076,(?s:.*?)"\\\\_SB_\.I2C\d"',)})

    def unknown(dtb):
        fdtput(dtb, "-t", "x", f"{BACKLIGHT_BUS}/backlight@11", "reg", "2c")
    cases.add("i2c-backlight-unknown-address", unknown, {"BKLT._HID": None, "BKLA._HID": "CLFN0008"},
              warnings=("no i2c-backlight part is known at address 0x2c",))

    def no_reg(dtb):
        fdtput(dtb, "-d", f"{BACKLIGHT_BUS}/backlight@11", "reg")
    cases.add("i2c-backlight-no-reg", no_reg, {"BKLT._HID": None, "BKLA._HID": "CLFN0008"},
              warnings=("backlight@11: i2c-backlight has no reg",))

    def two_cells(dtb):
        fdtput(dtb, "-t", "u", BACKLIGHT_BUS, "#address-cells", "2")
        fdtput(dtb, "-t", "u", f"{BACKLIGHT_BUS}/backlight@11", "reg", "0", "17")
        fdtput(dtb, "-t", "u", f"{BACKLIGHT_BUS}/backlight@76", "reg", "0", "118")
    cases.add("i2c-backlight-two-cell-address", two_cells, {"BKLT._HID": None, "BKLA._HID": None},
              warnings=("backlight@11: i2c-backlight reg is not one single-cell address",
                        "backlight@76: i2c-backlight reg is not one single-cell address"))

    def two_entries(dtb):
        fdtput(dtb, "-t", "u", f"{BACKLIGHT_BUS}/backlight@11", "reg", "17", "118")
    cases.add("i2c-backlight-two-reg-entries", two_entries, {"BKLT._HID": None, "BKLA._HID": "CLFN0008"},
              warnings=("backlight@11: i2c-backlight reg is not one single-cell address",))

    def second_bus(dtb, compatible="qcom,i2c-geni"):
        bus = "/soc/geniqup@8c0000/i2c@88c000"
        fdtput(dtb, "-c", bus, f"{bus}/backlight@76")
        fdtput(dtb, "-t", "s", bus, "compatible", compatible)
        fdtput(dtb, "-t", "u", bus, "reg", str(0x88c000), str(0x4000))
        fdtput(dtb, "-t", "u", bus, "interrupts", "0", "585", "4")
        fdtput(dtb, "-t", "u", bus, "#address-cells", "1")
        fdtput(dtb, "-t", "u", bus, "#size-cells", "0")
        fdtput(dtb, "-t", "s", f"{bus}/backlight@76", "compatible", "i2c-backlight")
        fdtput(dtb, "-t", "u", f"{bus}/backlight@76", "reg", str(0x76))
    cases.add("aw99706-second-part", second_bus, {"BKLT._HID": "CLFN0006", "BKLA._HID": "CLFN0008"},
              resources={"BKLA": (r'I2cSerialBusV2 \(0x0076,(?s:.*?)"\\\\_SB_\.I2C1"',
                                  r'_STR, Unicode \("/soc/geniqup@8c0000/i2c@88c000/backlight@76"\)')},
              warnings=("backlight@76 is a second CLFN0008; not published",))

    def first_unpublished(dtb):
        second_bus(dtb, "vendor,unknown-i2c")
    cases.add("aw99706-first-bus-unpublished", first_unpublished, {"BKLT._HID": "CLFN0006", "BKLA._HID": "CLFN0008"},
              resources={"BKLA": (r'I2cSerialBusV2 \(0x0076,(?s:.*?)"\\\\_SB_\.I2C0"',
                                  r'_STR, Unicode \("/soc/geniqup@8c0000/i2c@888000/backlight@76"\)')},
              warnings=("backlight@76 has no published I2C bus",))
    return cases.run()


def subsystem_code(dtb, amplifiers):
    """The _SUB of a tree, worked out from its properties apart from the kernel's own code."""
    crc = 0
    parts = [("/", name) for name in ("qcom,msm-id", "qcom,board-id", "compatible", "model")]
    parts.append(("/soc/sound", "qcom,model"))
    for node in amplifiers:
        parts += [(node, "compatible"), (node, "reg")]
    for node, name in parts:
        value = subprocess.check_output(["fdtget", "-t", "bx", str(dtb), node, name], text=True)
        crc = zlib.crc32(bytes(int(byte, 16) for byte in value.split()), crc)
    return f"QCOM{crc & 0xffff or 0xffff:04X}"


def subsystem(source, output):
    cases = Cases(source, output, AMPLIFIER)
    first, second = (f"{AMPLIFIER_BUS}/amplifier@{address}" for address in ("34", "37"))

    def named(dtb, board="8"):
        fdtput(dtb, "-t", "u", "/", "qcom,msm-id", "618", "131072")
        fdtput(dtb, "-t", "u", "/", "qcom,board-id", board, "0")
        fdtput(dtb, "-t", "s", "/", "model", "Fixture machine")
        fdtput(dtb, "-c", "/soc/sound")
        fdtput(dtb, "-t", "s", "/soc/sound", "compatible", "qcom,sun-asoc-snd")
        fdtput(dtb, "-t", "s", "/soc/sound", "qcom,model", "fixture-snd-card")

    def other_board(dtb):
        named(dtb, "11")

    def one_amplifier(dtb):
        named(dtb)
        fdtput(dtb, "-t", "s", second, "status", "disabled")

    codes = []
    for name, edit, amplifiers in (("subsystem-named", named, (first, second)),
                                   ("subsystem-other-board", other_board, (first, second)),
                                   ("subsystem-one-amplifier", one_amplifier, (first,))):
        scratch = output / f"{name}.dtb"
        shutil.copyfile(cases.base, scratch)
        edit(scratch)
        codes.append(subsystem_code(scratch, amplifiers))
        cases.add(name, edit, {"PSUB": codes[-1]}, absent=("does not name the machine",))
    assert len(set(codes)) == len(codes), f"the fixtures share a subsystem id: {codes}"
    cases.add("subsystem-unnamed", None, {"PSUB": "QCOM0000"}, warnings=("does not name the machine",))

    def unknown_amplifiers(dtb):
        named(dtb)
        for node in (first, second):
            fdtput(dtb, "-t", "s", node, "compatible", "vendor,unknown-amplifier")
    cases.add("subsystem-unknown-amplifiers", unknown_amplifiers, {"PSUB": "QCOM0000"},
              warnings=("no driver knows an amplifier of the sound card",))
    return cases.run()


def amplifier(source, output):
    cases = Cases(source, output, AMPLIFIER)
    cases.add("aw882xx", None, {"AWPA._HID": "CLFN000A", "AWPA.CHNL": 0x4},
              resources={"AWPA": (r'I2cSerialBusV2 \(0x0034,(?s:.*?)I2cSerialBusV2 \(0x0037,'
                                  r'(?s:.*?)GpioIo \((?s:.*?)0x0078(?s:.*?)GpioIo \((?s:.*?)0x0080',)})

    def no_reset(dtb):
        fdtput(dtb, "-d", f"{AMPLIFIER_BUS}/amplifier@37", "reset-gpio")
    cases.add("aw882xx-missing-reset", no_reset, {"AWPA._HID": None},
              warnings=("amplifier@37 has no usable reset GPIO", "AWPA is not published"))

    def wide_channel(dtb):
        fdtput(dtb, "-t", "u", f"{AMPLIFIER_BUS}/amplifier@34", "sound-channel", "4")
    cases.add("aw882xx-wide-channel", wide_channel, {"AWPA._HID": None},
              warnings=("amplifier@34 has no 2-bit sound-channel", "AWPA is not published"))

    def no_channel(dtb):
        fdtput(dtb, "-d", f"{AMPLIFIER_BUS}/amplifier@37", "sound-channel")
    cases.add("aw882xx-missing-channel", no_channel, {"AWPA._HID": None},
              warnings=("amplifier@37 has no 2-bit sound-channel", "AWPA is not published"))

    def five(dtb):
        tlmm = str(phandle(dtb, "/soc/pinctrl@f100000"))
        for address, pin in ((0x35, 121), (0x36, 122), (0x38, 123)):
            node = f"{AMPLIFIER_BUS}/amplifier@{address:x}"
            fdtput(dtb, "-c", node)
            fdtput(dtb, "-t", "s", node, "compatible", "awinic,aw882xx_smartpa")
            fdtput(dtb, "-t", "u", node, "reg", str(address))
            fdtput(dtb, "-t", "u", node, "reset-gpio", tlmm, str(pin), "0")
            fdtput(dtb, "-t", "u", node, "sound-channel", "0")
    cases.add("aw882xx-five-parts", five, {"AWPA._HID": None},
              warnings=("is past the 4 amplifiers CHNL holds", "AWPA is not published"))
    return cases.run()


def handheld(source, output):
    """A Kera board: Eliza's IDs, and what only the machine description states."""
    cases = Cases(source, output, HANDHELD)

    def gpio(*pins):
        return "(?s:.*?)".join(rf"GpioIo \((?s:.*?)0x{pin:04X}" for pin in pins)

    uart = r'UartSerialBusV2 \(0x0001C200, DataBitsEight, StopBitsOne,(?s:.*?)FlowControlNone,(?s:.*?)"\\\\_SB_\.U'
    falling = r"GpioInt \(Edge, ActiveLow,(?s:.*?)0x{:04X}(?s:.*?)"
    cases.add("handheld", None,
              {"GIO0._HID": "QCOMF4D0", "GPAD._HID": "CLFN000E",
               "AWPA._HID": "CLFN0010", "AWPA.CHNL": 1,
               "FTS0._HID": "CLFN000F", "FTS0._UID": 0, "FTS0.TSRX": 1280, "FTS0.TSRY": 960,
               "FTS0.PWMM": 102, "FTS0.PHMM": 76, "FTS0.TSOR": 0,
               "FTS1._HID": "CLFN000F", "FTS1._UID": 1, "FTS1.TSRX": 1080, "FTS1.TSRY": 1920,
               "FTS1.PWMM": 86, "FTS1.PHMM": 152, "FTS1.TSOR": 2},
              resources={"GPAD": (uart + "(?s:.*?)" + gpio(54, 56),),
                         "AWPA": (gpio(127, 126),),
                         "FTS0": (falling.format(123) + gpio(124, 71, 72),),
                         "FTS1": (falling.format(13) + gpio(16, 74),)},
              verify=lambda dsl, log: ["an SM8750 ID on Kera"] if '"QCOMF1' in dsl else [])

    def other_board(dtb):
        fdtput(dtb, "-t", "u", "/", "qcom,board-id", "8", "1")
    cases.add("handheld-other-board", other_board,
              {"GPAD._HID": None, "FTS0._HID": "CLFN000F", "FTS0.PWMM": None, "FTS0.PHMM": None},
              warnings=("has no panel size",))

    bottom = "/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_xingxing_4_5_1280_960_cmd"

    def sized(dtb, width):
        fdtput(dtb, "-t", "u", bottom, "width-mm", *width)
        fdtput(dtb, "-t", "u", bottom, "height-mm", "75")
    cases.add("handheld-live-size", lambda dtb: sized(dtb, ("101",)), {"FTS0.PWMM": 101, "FTS0.PHMM": 75})
    cases.add("handheld-size-of-two-cells", lambda dtb: sized(dtb, ("0", "101")), {"FTS0.PWMM": None, "FTS0.PHMM": None},
              warnings=("has no panel size",))
    cases.add("handheld-size-too-large", lambda dtb: sized(dtb, ("4001",)), {"FTS0.PWMM": None, "FTS0.PHMM": None},
              warnings=("ignoring a physical size outside 1 to 4000 mm", "has no panel size"))

    def no_power(dtb):
        fdtput(dtb, "-d", "/soc/mcu_power_ctrl", "mcu_power_gpio")
    cases.add("handheld-no-mcu-power", no_power, {"GPAD._HID": None},
              warnings=("mcu_power_ctrl has no usable mcu_power_gpio",))

    def live_size(dtb):
        fdtput(dtb, "-t", "u", "/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_vtdr6130_fhd_plus_cmd",
               "qcom,mdss-pan-physical-width-dimension", "70")
    cases.add("handheld-half-sized-panel", live_size, {"FTS0.PWMM": 102, "FTS1.PWMM": None, "FTS1.PHMM": None},
              warnings=("has no panel size",))

    def two_families(dtb):
        fdtput(dtb, "-t", "s", "/soc/qcom,qupv3_1_geni_se@ac0000/i2c@a90000/amplifier@35", "compatible",
               "awinic,aw882xx_smartpa")
    cases.add("handheld-two-amplifier-families", two_families, {"AWPA._HID": None},
              warnings=("amplifier@35 is of another amplifier family", "AWPA is not published"))

    def described(name, old, new):
        """The machine data with one property of the handheld's description changed."""
        data = output / f"{name}-machine"
        shutil.copytree(TOP / "data/machine", data, dirs_exist_ok=True)
        path = data / "retroid-pocket-duo.dts"
        text = path.read_text()
        if old not in text:
            raise ValueError(f"{path} has no {old}")
        path.write_text(text.replace(old, new))
        return {"ACPI_DT_MACHINE_DATA": str(data)}

    for size, value in (("empty", ""), ("short", " = [00 01]"), ("long", " = <115200 0>")):
        name = f"handheld-{size}-described-speed"
        cases.add(name, None, {"GPAD._HID": None}, warnings=("malformed max-speed",),
                  environment=described(name, "max-speed = <115200>", f"max-speed{value}"))
        name = f"handheld-{size}-described-size"
        cases.add(name, None, {"FTS0.PWMM": 102, "FTS1.PWMM": None, "FTS1.PHMM": None},
                  warnings=("primary-panel has a malformed panel size", "has no panel size"),
                  environment=described(name, "width-mm = <86>", f"width-mm{value}"))

    touch_bus = "/soc/qcom,qupv3_2_geni_se@8c0000/i2c@880000"

    def spi_touch(dtb):
        fdtput(dtb, "-t", "s", touch_bus, "compatible", "qcom,spi-geni")
        fdtput(dtb, "-t", "u", f"{touch_bus}/touchscreen@38", "reg", "0")
    cases.add("handheld-touch-on-spi", spi_touch, {"FTS0._HID": "CLFN000F", "FTS1._HID": None},
              warnings=("touchscreen@38 has no published I2C bus",))

    def clock_controller(dtb):
        node = "/soc/clock-controller@100000"
        fdtput(dtb, "-c", node)
        fdtput(dtb, "-t", "s", node, "compatible", "qcom,eliza-gcc")
        fdtput(dtb, "-t", "x", node, "reg", "100000", "1f4200")
        fdtput(dtb, "-t", "u", node, "#clock-cells", "1")
        fdtput(dtb, "-t", "u", node, "phandle", "4096")

    def cut_clocks(dtb):
        clock_controller(dtb)
        fdtput(dtb, "-t", "u", touch_bus, "clocks", "4096")
    cases.add("handheld-clock-without-index", cut_clocks, {"FTS1._HID": "CLFN000F"},
              warnings=("i2c@880000's clocks end inside the entry for clock-controller@100000",),
              absent=("which this table does not map",))

    def ragged_clocks(dtb):
        clock_controller(dtb)
        fdtput(dtb, "-t", "bx", touch_bus, "clocks", "0", "0", "10", "0", "0", "0")
    cases.add("handheld-clocks-not-cells", ragged_clocks, {"FTS1._HID": "CLFN000F"},
              warnings=("i2c@880000's clocks are not whole cells",), absent=("which this table does not map",))

    def many_pins(dtb):
        node = "/soc/pinctrl@f000000/many-pins"
        fdtput(dtb, "-c", node)
        fdtput(dtb, "-t", "s", node, "pins", *(f"gpio{pin}" for pin in range(80, 150)))
        fdtput(dtb, "-t", "s", node, "function", "gpio")
        fdtput(dtb, "-t", "u", node, "phandle", "4097")
        fdtput(dtb, "-t", "u", touch_bus, "pinctrl-0", "4097")
    cases.add("handheld-seventy-pins", many_pins, {"FTS1._HID": "CLFN000F"}, absent=("than fits",),
              tables=(r"P050,\s+32", r"P08F,\s+32", r"P090,\s+32", r"P095,\s+32"))

    display = "/soc/lower-display"

    def second_display(dtb):
        fdtput(dtb, "-t", "s", "/soc/qcom,mdss_mdp@ae00000", "compatible", "qcom,sde-kms")
        fdtput(dtb, "-t", "x", "/soc/qcom,mdss_mdp@ae00000", "reg", "ae00000", "100000")
        fdtput(dtb, "-c", display)
        fdtput(dtb, "-t", "s", display, "compatible", "qcom,dsi-display")
        fdtput(dtb, "-t", "s", display, "label", "secondary")
    cases.add("handheld-empty-second-display", second_display, {"GPU0._UID": 0},
              absent=("lower-display", "secondary display"))

    def unwired_panel(dtb):
        second_display(dtb)
        panel = "/soc/qcom,mdss_mdp@ae00000/qcom,mdss_dsi_xingxing_4_5_1280_960_cmd"
        fdtput(dtb, "-t", "u", display, "qcom,dsi-default-panel", str(phandle(dtb, panel)))
    cases.add("handheld-second-panel-unwired", unwired_panel, {"GPU0._UID": 0},
              warnings=("is on the secondary display but has no qcom,dsi-sec-ctrl-num",))

    def dangling_panel(dtb):
        second_display(dtb)
        fdtput(dtb, "-t", "u", display, "qcom,dsi-default-panel", "57005")
    cases.add("handheld-second-panel-dangling", dangling_panel, {"GPU0._UID": 0},
              warnings=("lower-display names a panel that is not in the tree",))

    def short_panel(dtb):
        second_display(dtb)
        fdtput(dtb, "-t", "bx", display, "qcom,dsi-default-panel", "0", "1")
    cases.add("handheld-second-panel-short", short_panel, {"GPU0._UID": 0},
              warnings=("lower-display names a panel that is not in the tree",))
    return cases.run()


def haptics(source, output):
    cases = Cases(source, output, AMPLIFIER)
    left = f"{AMPLIFIER_BUS}/amplifier@34"
    right = f"{AMPLIFIER_BUS}/amplifier@37"

    def pair(dtb):
        fdtput(dtb, "-t", "s", left, "compatible", "awinic,haptic_hv_l")
        fdtput(dtb, "-t", "s", right, "compatible", "awinic,haptic_hv_r")
        controller = str(phandle(dtb, "/soc/pinctrl@f100000"))
        fdtput(dtb, "-t", "u", left, "irq-gpio", controller, "96", "0")
        fdtput(dtb, "-t", "u", right, "irq-gpio", controller, "163", "0")

    def explicit_irq(dtb):
        pair(dtb)
        controller = str(phandle(dtb, "/soc/pinctrl@f100000"))
        fdtput(dtb, "-t", "u", left, "interrupt-parent", controller)
        fdtput(dtb, "-t", "u", left, "interrupts", "96", "1")
        fdtput(dtb, "-d", right, "irq-gpio")
        fdtput(dtb, "-t", "u", right, "interrupts-extended", controller, "163", "8")

    def missing_irq(dtb):
        pair(dtb)
        fdtput(dtb, "-d", right, "irq-gpio")

    def disabled(dtb):
        pair(dtb)
        fdtput(dtb, "-t", "s", left, "status", "disabled")
        fdtput(dtb, "-t", "s", right, "status", "disabled")

    cases.add("haptics-pair", pair, {"HAPT._HID": "CLFN000B", "HAPT._STA": 15},
              resources={"HAPT": (r'I2cSerialBusV2 \(0x0034,(?s:.*?)I2cSerialBusV2 \(0x0037,'
                                  r'(?s:.*?)GpioIo \((?s:.*?)0x0078(?s:.*?)GpioIo \((?s:.*?)0x0080'
                                  r'(?s:.*?)GpioInt \(Edge, ActiveLow,(?s:.*?)0x0060'
                                  r'(?s:.*?)GpioInt \(Edge, ActiveLow,(?s:.*?)0x00A3',)})
    cases.add("haptics-explicit", explicit_irq, {"HAPT._HID": "CLFN000B"},
              resources={"HAPT": (r'GpioInt \(Edge, ActiveHigh,(?s:.*?)0x0060'
                                  r'(?s:.*?)GpioInt \(Level, ActiveLow,(?s:.*?)0x00A3',)})
    cases.add("haptics-disabled", disabled, {"HAPT._HID": None})
    cases.add("haptics-missing-irq", missing_irq, {"HAPT._HID": None},
              warnings=("has no usable interrupt GPIO", "HAPT is not published"))
    return cases.run()

def camera_resources(banks=(), interrupts=(), message=None):
    def verify(dsl, log):
        block = device_block(dsl, "CMSS") or ""
        text = re.sub(r"//[^\n]*", "", block)
        memory = re.findall(r"Memory32Fixed \(ReadWrite,\s*(0x\w+),\s*(0x\w+),", text)
        actual = [(int(a, 16), int(b, 16)) for a, b in memory]
        if actual != list(banks) or text.count("Memory32Fixed (") != len(banks):
            yield f"unexpected camera ranges {actual}"
        irq = re.findall(r"Interrupt \(ResourceConsumer, (\w+), (\w+), Exclusive,[^)]*\)\s*\{\s*(0x\w+),", text)
        actual = [(int(gsi, 16) - 32, trigger, polarity) for trigger, polarity, gsi in irq]
        if actual != list(interrupts) or text.count("Interrupt (") != len(interrupts):
            yield f"unexpected camera IRQs {actual}"
        if not banks and block:
            yield "invalid CMSS published"
        if message and not any(line.startswith(message[0] + " ") and message[1] in line for line in log.splitlines()):
            yield f"missing diagnostic {message}"
    return verify


def cci_lanes():
    """SM8750 default and sleep states, checked against Linux when available."""
    lanes = (((113, 1), (114, 1)), ((115, 1), (116, 1)),
             ((117, 1), (118, 1)), ((111, 2), (164, 2)),
             ((112, 1), (153, 1)), ((119, 1), (120, 1)))
    if "CAMSS_LINUX" in os.environ:
        linux = Path(os.environ["CAMSS_LINUX"])
        tree = (linux / "arch/arm64/boot/dts/qcom/sm8750.dtsi").read_text()
        pins = (linux / "drivers/pinctrl/qcom/pinctrl-sm8750.c").read_text()
        for i, pair in enumerate(lanes):
            for state in ("default", "sleep"):
                name = f"cci{i//2}_{i%2}_{state}"
                groups = tree.split(name + ":", 1)[1].split("\n\t\t\t};", 1)[0]
                for (pin, mux), fn in zip(pair, ("cci_i2c_sda", "cci_i2c_scl")):
                    if not re.search(rf'pins = "gpio{pin}";\s+function = "{fn}"', groups):
                        raise ValueError(f"{name}: missing gpio{pin} {fn}")
                    row = re.search(rf"PINGROUP\({pin},\s*([^)]+)\)", pins)
                    if not row or row[1].split(",")[mux-1].strip() != fn:
                        raise ValueError(f"{name}: wrong GPIO{pin} mux {mux}")
    return lanes


def camss(source, output):
    cases = Cases(source, output, TOP / "tests/acpi/qcom-camss.dts")
    present = {"CMSS._HID": "QCOMF190", "CMSS._STA": 15}
    absent = {"CMSS._HID": None, "CMSS._STA": None}
    banks = [(0xac7b000, 0x1000), (0xadaf000, 0x2000), (0xad27000, 0x2b00),
             (0xac86000, 0x10000), (0xad6d000, 0x2800)]
    irqs = [(426, "Edge", "ActiveHigh"), (448, "Edge", "ActiveLow"), (601, "Level", "ActiveHigh"),
            (433, "Level", "ActiveLow"), (605, "Edge", "ActiveHigh"), (606, "Edge", "ActiveHigh")]
    pmic = {"CMSS": (r'I2cSerialBusV2 \(0x002F,(?s:.*?)0x00061A80,(?s:.*?)"\\\\_SB_\.I2C\d"',
                     r'(?s)^(?!.*I2cSerialBus.*I2cSerialBus)')}
    no_pmic = {"CMSS": (r"(?s)^(?!.*I2cSerialBus)",)}
    cases.add("camss-split", None, present, resources=pmic, verify=camera_resources(banks, irqs))
    reset = {"CMSS": (r"GpioIo \((?s:.*?)0x000B", r"(?s)^(?!.*GpioIo.*0x005C)")}
    cases.add("camss-reset", None, present, resources=reset, verify=camera_resources(banks, irqs))

    def second_reset(dtb):
        tlmm = phandle(dtb, "/pinctrl@f100000")
        fdtput(dtb, "-c", "/cci@ac7c000/sensor")
        fdtput(dtb, "-t", "s", "/cci@ac7c000/sensor", "compatible", "qcom,cam-sensor")
        fdtput(dtb, "-t", "u", "/cci@ac7c000/sensor", "reset-gpios", str(tlmm), "7", "1")

    def bad_reset(dtb):
        fdtput(dtb, "-t", "u", "/cci@ac7b000/sensor", "gpio-reset", "2")

    two_banks = banks[:1] + [(0xac7c000, 0x1000)] + banks[1:]
    two_irqs = irqs[:1] + [(427, "Edge", "ActiveHigh")] + irqs[1:]
    cases.add("camss-both-resets", second_reset, present,
              resources={"CMSS": (r"(?s)GpioIo .*?0x000B.*?GpioIo .*?0x0007",)},
              verify=camera_resources(two_banks, two_irqs))
    cases.add("camss-reset-range", bad_reset, present, resources={"CMSS": (r"(?s)^(?!.*GpioIo)",)},
              warnings=("sensor: invalid camera reset",), verify=camera_resources(banks, irqs))
    cases.add("camss-simple-bus", None, present, resources=pmic, verify=camera_resources(banks, irqs),
              owner=TOP / "tests/acpi/simple-bus-owner.c")

    def remove_sensor(dtb):
        fdtput(dtb, "-r", "/cci@ac7b000/sensor")

    def disable_sensor(dtb):
        fdtput(dtb, "-t", "s", "/cci@ac7b000/sensor", "status", "disabled")

    def siblings(dtb):
        fdtput(dtb, "-c", "/cci@ac7b000/second")
        fdtput(dtb, "-t", "s", "/cci@ac7b000/second", "compatible", "qcom,cam-sensor")

    def shared(dtb):
        siblings(dtb)
        vio = phandle(dtb, "/geniqup@8c0000/i2c@888000/regulator@2f/ldo-7")
        fdtput(dtb, "-t", "u", "/cci@ac7b000/second", "cam_vio-supply", str(vio))

    bus = "/geniqup@8c0000/i2c@888000"
    chip = bus + "/regulator@2f"
    sensor = "/cci@ac7b000/sensor"

    def prop(node, name, value, kind="s"):
        return lambda dtb: fdtput(dtb, "-t", kind, node, name, value)

    def camera_power(enabled):
        check_banks = camera_resources(banks, irqs)
        def verify(dsl, log):
            yield from check_banks(dsl, log)
            block = device_block(dsl, "PEP0") or ""
            controller = device_block(dsl, "CMSS") or ""
            if not enabled:
                if ("Method (CPMX" in block or '"XMPC"' in block or "Method (CPLN" in controller
                        or "Method (CSTS" in controller):
                    yield "invalid camera clock produced a PEP component"
                return
            if 'Method (CPLN' not in controller:
                yield "missing clock component map"
            else:
                mapped = re.findall(r'"((?:cam_cc_|cam_bist_)[^"]+)"', controller)
                if mapped != ["cam_cc_cci_0_clk", "cam_bist_mclk_cc_mclk3_clk"]:
                    yield "unexpected component map " + str(mapped)
            if "Method (CSTS, 1, Serialized)" not in controller:
                yield "missing clock status method"
            else:
                method = controller.split("Method (CSTS", 1)[1].split("Method (", 1)[0]
                fields = ["GCAH", "GCXO", "GMAH", "GDCK", "TGDS", "GHFA", "CTAH", "BCC0", "BMC3"]
                positions = [method.find(word) for word in ["0x43535409"] + fields]
                if -1 in positions or positions != sorted(positions):
                    yield "unsafe camera clock read order"
                if "0x80000001" not in method or "0x80000000" not in method:
                    yield "missing camera clock halt or power-on check"
                for name, address in (("RGCA", 0x126004), ("RGCX", 0x126034), ("RGMA", 0x1a0004),
                                      ("RGHF", 0x126014), ("RGDS", 0xadf134c), ("RCAH", 0xadf13ac),
                                      ("RCC0", 0xadf1284), ("RMC3", 0xad5406c)):
                    expr = rf"OperationRegion \({name}, SystemMemory, 0x0*{address:X}, 0x04\)"
                    if not re.search(expr, controller):
                        yield "wrong clock observation window " + name
            if 'Method (CPMX' not in block or '"XMPC"' not in block:
                yield "missing camera PEP entry"
                return
            entry = block.split('Method (CPMX', 1)[1].split('Method (', 1)[0]
            # Every component holds the top domain itself, and lets go of it last.
            held = ["cam_cc_core_ahb_clk", "cam_cc_cam_top_fast_ahb_clk",
                    "cam_cc_cam_top_ahb_clk", "gcc_camera_hf_axi_clk", "cam_cc_titan_top_gdsc"]
            order = re.findall(r'"((?:gcc_|cam_)[^"]+)"', entry)
            if order != [name for clock in ("cam_bist_mclk_cc_mclk3_clk", "cam_cc_cci_0_clk")
                         for name in [clock] + held + held[::-1] + [clock]]:
                yield "unexpected vote sequence " + str(order)
            if entry.count('"COMPONENT"') != 3 or entry.count('"FSTATE"') != 6 or '"DSTATE"' in entry:
                yield "unexpected device or component states"
            yield from check_fstates(entry, 3)
            if "0x023C3460" not in entry or "0x0124F800" not in entry:
                yield "incorrect control or sensor clock rate"
            def decode(word):
                return {"Zero": 0, "One": 1}[word] if word in ("Zero", "One") else int(word, 16)
            pads = [tuple(decode(w.strip()) for w in values.split(",") if w.strip())
                    for values in re.findall(r'"TLMMGPIO",\s+Package \(0x06\)\s+\{([^}]+)\}', entry)]
            if pads != [(92, 0, 1, 0, 1, 0), (92, 0, 1, 0, 0, 0),
                        (114, 0, 1, 0, 1, 0), (113, 0, 1, 0, 1, 0),
                        (113, 0, 1, 0, 3, 0), (114, 0, 1, 0, 3, 1)]:
                yield f"wrong camera active and sleep pins {pads}"
        return verify

    def check_fstates(entry, count):
        if any(x in entry for x in ('"DSTATE"', 'PREPARE_', 'INIT_', '"PSTATE_SET"', '"PSTATE"')):
            yield "unexpected camera preparation or performance states"
        components = entry.split('"COMPONENT"')[1:]
        if len(components) != count:
            yield "wrong PoFx component count"
        for component in components:
            if not re.search(r'Package \(0x02\)\s+\{\s+"FSTATE",\s+Zero\s+\}', component):
                yield "F0 must be empty"
            if re.findall(r'"FSTATE",\s+(Zero|One)', component) != ["Zero", "One"]:
                yield "F0 and F1 must be in order"
            if re.findall(r'"(ENTER|EXIT)"', component) != ["ENTER", "EXIT"]:
                yield "unbalanced F1 resources"
            if not re.search(r'Package \(0x02\)\s+\{\s+"ABANDON_FSTATE",\s+One\s+\}', component):
                yield "a removed driver leaves the component on"

    def vendor_clocks(dtb):
        fdtput(dtb, "-t", "s", "/", "compatible", "qcom,sun")
        fdtput(dtb, "-t", "s", "/clock-controller@ade0000", "compatible", "qcom,sun-camcc")
        fdtput(dtb, "-t", "s", "/clock-controller@ad50000", "compatible", "qcom,sun-cambistmclkcc-v2")

    def bad_source(dtb):
        ph = phandle(dtb, "/clock-controller@ad50000")
        fdtput(dtb, "-t", "u", sensor, "clocks", str(ph), "7")

    cci_only = present | {"CMSS.CPLN": [9, 1, 0, 0, 0, 0, "cam_cc_cci_0_clk", 37500000]}

    def one_warning(text):
        def verify(dsl, log):
            if sum(line.startswith("W ") and text in line for line in log.splitlines()) != 1:
                yield "expected exactly one warning for " + text
        return verify

    def broken_sibling(dtb):
        shared(dtb)
        fdtput(dtb, "-t", "u", "/cci@ac7b000/second", "cci-master", "0")

    cases.add("camss-pep", None, present, verify=camera_power(True))
    cases.add("camss-pep-clockless-sibling", broken_sibling, present, verify=camera_power(True),
              warnings=("unavailable sensor clock",))
    cases.add("camss-pep-clockless", lambda dtb: fdtput(dtb, "-d", sensor, "clocks"),
              cci_only, verify=one_warning("unavailable sensor clock"))
    cases.add("camss-pep-vendor", vendor_clocks, present, verify=camera_power(True))
    cases.add("camss-pep-no-clock", prop("/clock-controller@ad50000", "status", "disabled"),
              cci_only, verify=one_warning("unavailable sensor clock"))
    cases.add("camss-pep-bad-source", bad_source, cci_only,
              warnings=("unavailable sensor clock",))
    cases.add("camss-pep-bad-rate", prop(sensor, "clock-rates", "1234", "u"),
              cci_only, verify=one_warning("unsupported rate"))
    tlmm = "/pinctrl@f100000"
    cases.add("camss-pep-reserved", prop(tlmm, "qcom,gpios-reserved", "113", "u"),
              present, verify=camera_power(False), warnings=("invalid CCI pin state",))
    cases.add("camss-pep-invalid-mux", prop(tlmm + "/scl-active", "pins", "gpio114oops"),
              present, verify=camera_power(False), warnings=("invalid CCI pin state",))
    cases.add("camss-pep-wrong-sleep", prop(tlmm + "/mclk-sleep", "pins", "gpio94"),
              cci_only, verify=one_warning("invalid sensor pin state"))
    cases.add("camss-pep-bad-master", prop(sensor, "cci-master", "2", "u"),
              present, verify=camera_power(False), warnings=("invalid CCI pin state",))

    def short_mclk(dtb):
        fdtput(dtb, "-t", "x", "/clock-controller@ad50000", "reg", "ad50000", "406c")

    def no_status(dsl, log):
        yield from camera_resources(banks_for_status, irqs_for_status)(dsl, log)
        block = device_block(dsl, "CMSS") or ""
        if "Method (CSTS" in block or "OperationRegion (RGCA" in block:
            yield "incomplete camera clock status window was emitted"

    banks_for_status, irqs_for_status = banks, irqs
    cases.add("camss-pep-short-mclk", short_mclk, present, verify=no_status,
              warnings=("omitting clock status",))

    def different_supply(dtb):
        siblings(dtb)
        alt = bus + "/regulator@30"
        fdtput(dtb, "-c", alt)
        fdtput(dtb, "-t", "s", alt, "compatible", "will,wl2868c")
        fdtput(dtb, "-t", "u", alt, "reg", "48")
        fdtput(dtb, "-c", alt + "/ldo")
        fdtput(dtb, "-t", "u", alt + "/ldo", "phandle", "99")
        fdtput(dtb, "-t", "u", "/cci@ac7b000/second", "cam_vio-supply", "99")

    def overlap(dtb):
        fdtput(dtb, "-t", "x", "/phy@adaf000", "reg", "ac87000", "2000")

    def duplicate(dtb):
        fdtput(dtb, "-t", "u", "/ife@ac86000", "interrupts", "0", "601", "1")

    def missing(dtb):
        fdtput(dtb, "-r", "/phy@adaf000")

    def missing_all(dtb):
        for node in ("phy@adaf000", "csid@ad27000", "ife@ac86000", "csid-lite@ad6d000", "ife-lite@ad6d000"):
            fdtput(dtb, "-r", "/" + node)

    def bridge_only(dtb):
        fdtput(dtb, "-t", "s", "/cci@ac7b000/i2c-bus@0/sensor@1a", "status", "disabled")

    skipped = camera_resources(message=("I", "no enabled camera sensor"))
    cases.add("camss-no-sensor", remove_sensor, absent, verify=skipped)
    cases.add("camss-disabled", disable_sensor, absent, verify=skipped)
    cases.add("camss-shared-cci", shared, present, resources=pmic, verify=camera_resources(banks, irqs))
    cases.add("camss-geni-i2c", prop(bus, "compatible", "qcom,geni-i2c"), present,
              resources=pmic, verify=camera_resources(banks, irqs))
    for name, edit, reason in (
        ("missing-supply", siblings, "second: missing cam_vio-supply"),
        ("invalid-supply", prop(sensor, "cam_vio-supply", "0", "u"), "sensor: invalid cam_vio-supply"),
        ("mixed-supply", different_supply, "sensor: different camera regulator"),
        ("bad-phandle", prop(sensor, "cam_vio-supply", "99", "u"), "sensor: unresolved cam_vio-supply"),
        ("no-ldo", prop(chip + "/ldo-7", "status", "disabled"), "ldo-7: disabled camera supply"),
        ("no-pmic", prop(chip, "status", "disabled"), "regulator@2f: disabled camera regulator"),
        ("wrong-chip", prop(chip, "compatible", "regulator-fixed"), "regulator@2f: unsupported camera regulator"),
        ("no-bus", prop(bus, "status", "disabled"), "i2c@888000: disabled camera bus"),
        ("wrong-bus", prop(bus, "compatible", "simple-bus"), "i2c@888000: unsupported camera bus"),
        ("no-path", lambda dtb: fdtput(dtb, "-d", bus, "reg"), "i2c@888000: unpublished camera bus"),
        ("bad-address", prop(chip, "reg", "128", "u"), "regulator@2f: invalid camera I2C address"),
        ("bad-speed", prop(bus, "clock-frequency", "0", "u"), "i2c@888000: invalid camera bus speed"),
    ):
        cases.add("camss-" + name, edit, present, resources=no_pmic, verify=camera_resources(banks, irqs),
                  warnings=(reason,))
    cases.add("camss-overlap", overlap, absent, verify=camera_resources(message=("E", "overlapping camera range")))
    cases.add("camss-duplicate", duplicate, absent, verify=camera_resources(message=("E", "duplicate camera GSI 633")))
    cases.add("camss-missing", missing, absent, verify=camera_resources(message=("E", "missing camera CSIPHY")))
    cases.add("camss-no-banks", missing_all, absent, verify=camera_resources(message=("E", "missing camera CSIPHY")))
    split_power = camera_power(True)
    split_no_power = camera_power(False)
    mainline = Cases(source, output, TOP / "tests/acpi/qcom-camss-aggregate.dts")
    banks = [(0xac7b000, 0x1000)]
    banks.extend((a, 0x2b00) for a in (0xad27000, 0xad2a000, 0xad2d000))
    banks.extend((a, 0xa00) for a in (0xad6d000, 0xad72000))
    banks.extend((0xada9000 + n * 0x2000, 0x2000) for n in range(6))
    banks.extend((0xad8b000 + n * 0x1000, 0x400) for n in range(3))
    banks.extend((0xac86000 + n * 0x10000, 0x10000) for n in range(3))
    banks.extend((a, 0x3000) for a in (0xad6e000, 0xad73000))
    irqs = [(spi, "Edge", "ActiveHigh") for spi in
            (426, 601, 603, 431, 605, 376, 477, 478, 479, 448, 122, 89, 433, 436, 457, 606, 377)]
    def stream(case, expected):
        def verify(dsl, log):
            path = output / case / "IORT.aml"
            if not path.exists():
                if expected is not None:
                    yield "missing IORT table"
                return
            table = path.read_bytes()
            if table[:4] != b"IORT" or sum(table) % 256 or len(table) != struct.unpack_from("<I", table, 4)[0]:
                yield "invalid IORT header"
                return
            nodes, pos = struct.unpack_from("<II", table, 36)
            parents = []
            found = []
            for _ in range(nodes):
                kind, size, _, _, count, off = struct.unpack_from("<BH BIII", table, pos)
                if kind == 3 and struct.unpack_from("<Q", table, pos + 16)[0] == 0x15000000:
                    parents.append(pos)
                if kind == 1 and table[pos+29:pos+40] == b"\\_SB_.CMSS\0":
                    if count != 1 or off < 40 or off + 20 > size:
                        yield "invalid number of camera mappings"
                        return
                    found.append((struct.unpack_from("<I", table, pos+20)[0],
                                  struct.unpack_from("<5I", table, pos+off)))
                pos += size
            if expected is None:
                if found:
                    yield "unexpected camera DMA mapping"
            elif len(parents) != 1 or found != [(expected, (0, 0, 0x1c00, parents[0], 1))]:
                yield f"wrong camera DMA stream or coherency {found}"
        return verify

    cb = "/camera-smmu/nonsecure"

    def mask_stream(dtb):
        fdtput(dtb, "-t", "u", cb, "iommus", str(phandle(dtb, "/iommu@15000000")), "7168", "15")

    cases.add("camss-ife-stream", None, present, verify=stream("camss-ife-stream", 1))
    for key, edit in (("disabled", prop(cb, "status", "disabled")),
                      ("ambiguous", prop("/camera-smmu/other", "cam-smmu-label", "ife")),
                      ("mask", mask_stream), ("provider", prop("/iommu@15000000", "status", "disabled")),
                      ("absent", lambda dtb: fdtput(dtb, "-d", cb, "iommus"))):
        case = "camss-ife-stream-" + key
        cases.add(case, edit, present, verify=stream(case, None), warnings=("no unique camera IFE stream",))
    mainline.add("camss-aggregate", None, present, verify=camera_resources(banks, irqs))
    mainline.add("camss-aggregate-stream", None, present, verify=stream("camss-aggregate-stream", 0))
    mainline.add("camss-no-stream", bridge_only, absent, verify=stream("camss-no-stream", None))
    mainline.add("camss-bridge", bridge_only, absent, verify=skipped)
    camera = "/cci@ac7b000/i2c-bus@0/sensor@1a"
    ext = "/camera-clock"
    internal = present | {"CMSS.CPLN": [9, 1, 1, 0, 0, 0, "cam_cc_cci_0_clk", 37500000,
                                         "cam_bist_mclk_cc_mclk1_clk", 24000000]}

    def external(dtb):
        for key in ("assigned-clocks", "assigned-clock-rates", "pinctrl-0", "pinctrl-names"):
            fdtput(dtb, "-d", camera, key)
        fdtput(dtb, "-t", "u", camera, "clocks", str(phandle(dtb, ext)))

    def disabled_external(dtb):
        external(dtb)
        fdtput(dtb, "-t", "s", ext, "status", "disabled")

    def invalid_external(dtb):
        external(dtb)
        fdtput(dtb, "-t", "u", ext, "clock-frequency", "0")

    def second_master(dtb):
        second = "/cci@ac7b000/i2c-bus@1/sensor@1b"
        fdtput(dtb, "-c", second, second + "/port", second + "/port/endpoint")
        fdtput(dtb, "-t", "s", second, "compatible", "sony,imx708")
        fdtput(dtb, "-t", "u", second, "reg", "27")
        fdtput(dtb, "-t", "u", second, "clocks", str(phandle(dtb, ext)))
        fdtput(dtb, "-t", "u", second + "/port/endpoint", "remote-endpoint",
               str(phandle(dtb, "/isp@ad27000/ports/port/endpoint")))

    def shared_power(components):
        def verify(dsl, log):
            yield from camera_resources(banks, irqs)(dsl, log)
            controller = device_block(dsl, "CMSS") or ""
            pep = device_block(dsl, "PEP0") or ""
            if not components:
                if any(name in controller + pep for name in ("CPLN", "CSTS", "CPMX", '"XMPC"')):
                    yield "invalid mainline power plan was published"
                return
            if "Method (CPMX" not in pep or '"XMPC"' not in pep or "Method (CSTS" not in controller:
                yield "missing mainline camera clock methods"
                return
            entry = pep.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
            if entry.count('"COMPONENT"') != components + 1 or entry.count('"FSTATE"') != 2 * (components + 1):
                yield "wrong number of mainline camera components"
            pins = [int(n, 16) for n in re.findall(r'"TLMMGPIO",\s+Package \(0x06\)\s+\{\s+(0x\w+)', entry)]
            yield from check_fstates(entry, components + 1)
            if pins != ([90] if components == 2 else []) + [116, 115, 114, 113, 113, 114, 115, 116]:
                yield f"missing, duplicated or fabricated camera pins {pins}"
            if components == 1 and ("mclk" in entry or "GMAH" in controller or "BMC" in controller):
                yield "external clock triggered MCLK register accesses or votes"
        return verify

    mainline.add("camss-default-only", None, internal, verify=shared_power(2),
                 warnings=("shared CCI state selects 4 pins",))

    def select_master(index, pair):
        def edit(dtb):
            cc = str(phandle(dtb, "/clock-controller@ade0000"))
            dev = "/cci@ac7b000"
            fdtput(dtb, "-t", "u", dev, "clocks", cc, "0", cc, str(19 + 2 * (index // 2)))
            fdtput(dtb, "-t", "u", dev + "/i2c-bus@0", "reg", str(index % 2))
            for num, state in enumerate(("default", "sleep")):
                group = f"{tlmm}/cci0-{state}"
                fdtput(dtb, "-t", "u", dev, f"pinctrl-{num}", str(phandle(dtb, group)))
                for (pin, mux), lane in zip(pair, ("sda", "scl")):
                    fdtput(dtb, "-t", "s", group + "/" + lane + "-pins", "pins", f"gpio{pin}")
        return edit

    def verify_master(pair):
        def verify(dsl, log):
            pep = device_block(dsl, "PEP0") or ""
            if "Method (CPMX" not in pep:
                yield "missing CCI power plan"
                return
            entry = pep.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
            matches = [part for part in entry.split('"COMPONENT"')[1:] if '"cam_cc_cci_' in part]
            if len(matches) != 1:
                yield "expected one CCI component"
                return
            actual = []
            for group in re.findall(r'"TLMMGPIO",\s+Package \(0x06\)\s+\{([^}]+)\}', matches[0]):
                words = [w.strip() for w in group.split(",")]
                actual.append((int(words[0], 16), 1 if words[2] == "One" else int(words[2], 16)))
            if actual != [*pair[::-1], *pair]:
                yield f"unexpected sleep/default CCI pins {actual}"
        return verify

    for index, pair in enumerate(cci_lanes()):
        mainline.add(f"camss-master-{index//2}-{index%2}", select_master(index, pair),
                     present, verify=verify_master(pair))
    phy = "/phy@adaf000"
    port = "/isp@ad27000/ports/port"
    rx = ["cam_cc_csiphy3_clk", 400000000, "cam_cc_csi3phytimer_clk", 400000000]
    def phy_plan(mclk, rate):
        return present | {"CMSS.CPLN": [9, 1, 1, 1, 0, 0, "cam_cc_cci_0_clk", 37500000,
                                         f"cam_bist_mclk_cc_mclk{mclk}_clk", rate] + rx}

    def phy_enable(dtb):
        fdtput(dtb, "-t", "u", sensor, "csiphy-sd-index", "3")

    def phy_wrong_timer(dtb):
        phy_enable(dtb)
        cc = str(phandle(dtb, "/clock-controller@ade0000"))
        fdtput(dtb, "-t", "u", phy, "clocks", cc, "48", cc, "38")

    def phy_wrong_supply(dtb):
        phy_enable(dtb)
        fdtput(dtb, "-t", "u", phy, "rgltr-min-voltage", "0", "1200000", "950000")

    def phy_missing_vote(dtb):
        phy_enable(dtb)
        fdtput(dtb, "-t", "s", "/analog-supply", "qcom,resource-name", "ldoz1")

    def phy_gap(dtb):
        phy_enable(dtb)
        fdtput(dtb, "-t", "s", "/analog-supply", "qcom,resource-name", "ldob5")

    def two_phys(dtb):
        phy_enable(dtb)
        shared(dtb)
        second = "/cci@ac7b000/second"
        rx4 = "/phy@adb1000"
        cc = str(phandle(dtb, "/clock-controller@ade0000"))
        mclk = str(phandle(dtb, "/clock-controller@ad50000"))
        fdtput(dtb, "-t", "u", second, "cci-master", "0")
        fdtput(dtb, "-t", "u", second, "csiphy-sd-index", "4")
        fdtput(dtb, "-t", "u", second, "clocks", mclk, "6")
        fdtput(dtb, "-t", "u", second, "clock-rates", "19200000")
        fdtput(dtb, "-t", "s", second, "pinctrl-names", "cam_default", "cam_suspend")
        for idx, label in enumerate(("mclk-active", "mclk-sleep")):
            fdtput(dtb, "-t", "u", second, "pinctrl-" + str(idx), str(phandle(dtb, tlmm + "/" + label)))
        fdtput(dtb, "-c", rx4)
        fdtput(dtb, "-t", "s", rx4, "compatible", "qcom,csiphy")
        fdtput(dtb, "-t", "x", rx4, "reg", "adb1000", "2000")
        fdtput(dtb, "-t", "u", rx4, "interrupts", "0", "122", "1")
        fdtput(dtb, "-t", "u", rx4, "cell-index", "4")
        fdtput(dtb, "-t", "u", rx4, "clocks", cc, "49", cc, "38")
        fdtput(dtb, "-t", "s", rx4, "regulator-names", "csi-vdd-1p2", "csi-vdd-0p9")
        fdtput(dtb, "-t", "u", rx4, "rgltr-min-voltage", "1200000", "896000")
        fdtput(dtb, "-t", "u", rx4, "rgltr-max-voltage", "1256000", "912000")
        for key, name in (("1p2", "pll"), ("0p9", "analog")):
            ph = str(phandle(dtb, "/" + name + "-supply/regulator"))
            fdtput(dtb, "-t", "u", rx4, "csi-vdd-" + key + "-supply", ph)

    def two_voters(dsl, log):
        block = device_block(dsl, "PEP0") or ""
        if "Method (CPMX" not in block:
            yield "missing camera performance states"
            return
        entry = block.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
        yield from check_fstates(entry, 5)
        components = entry.split('"COMPONENT"')[1:]
        if len(components) != 5:
            yield "unexpected number of camera components"
            return
        voltages = {"3": 880000, "4": 896000}
        for component in components[2:-1]:
            branches = set(re.findall(r'"cam_cc_csiphy([0-5])_clk"', component))
            if len(branches) != 1 or not branches.issubset(voltages):
                yield f"missing or duplicate PHY voter {branches}"
                return
            analog_uv = voltages.pop(branches.pop())
            votes = []
            for fields in re.findall(r'"PMICVREGVOTE",\s+Package \(0x06\)\s+\{([^}]+)\}', component):
                values = [v.strip() for v in fields.split(",") if v.strip()]
                votes.append((values[0].strip('"'), *[int({"One": "1", "Zero": "0"}.get(v, v), 16)
                                                     for v in values[1:]]))
            want = [("PPP_RESOURCE_ID_LDO1_F", 1, analog_uv, 0, 7, 0),
                    ("PPP_RESOURCE_ID_LDO3_G", 1, 1200000, 0, 7, 0),
                    ("PPP_RESOURCE_ID_LDO3_G", 1, 1200000, 1, 7, 0),
                    ("PPP_RESOURCE_ID_LDO1_F", 1, analog_uv, 1, 7, 0)]
            if votes != want:
                yield f"wrong independent camera rail votes {votes}"

    def phy_verify(dsl, log):
        pep = device_block(dsl, "PEP0") or ""
        controller = device_block(dsl, "CMSS") or ""
        if "Method (CPMX" not in pep:
            yield "missing camera PEP resources"
            return
        entry = pep.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
        yield from check_fstates(entry, 4)
        component = entry.split('"COMPONENT"')[-2]
        resources = re.findall(r'"((?:PPP_RESOURCE_ID_LDO|cam_cc_csi)[^"]+)"', component)
        order = ["PPP_RESOURCE_ID_LDO3_G", "PPP_RESOURCE_ID_LDO1_F", rx[0], rx[2]]
        if resources != order[::-1] + order or component.count('"PMICVREGVOTE"') != 4:
            yield f"incorrect receiver dependencies {resources}"
        if any(field not in controller for field in ("BPH3", "BTH3", "0x43535409")):
            yield "missing PHY branch status"
        for field, mask in (("BCC0", 2), ("BPH3", 1 << 15), ("BTH3", 1 << 21)):
            if not re.search(rf'{field} & 0x80000001\) == One\)\)\s+\{{\s+Local0 \|= 0x0*{mask:X}\b', controller):
                yield f"wrong {field} status bit"
        for clock in rx[::2]:
            if not re.search(rf'"{clock}",\s+0x08,\s+0x17D78400,\s+0x03', component):
                yield f"wrong enable or frequency request for {clock}"

    cases.add("camss-phy-split", phy_enable, phy_plan(3, 19200000), verify=phy_verify)
    cases.add("camss-phy-shared-rails", two_phys, present, verify=two_voters)
    mainline.add("camss-phy-aggregate", prop(port, "reg", "3", "u"),
                 phy_plan(1, 24000000), verify=phy_verify)
    for key, edit in (("timer", phy_wrong_timer), ("voltage", phy_wrong_supply),
                      ("provider", phy_missing_vote)):
        cases.add("camss-phy-wrong-" + key, edit, present, verify=split_power,
                  warnings=("incomplete camera PHY power resources",))

    # The PEP takes the number of such an LDO from its name, given that its bank has a range.
    def named_rail(dsl, log):
        pep = device_block(dsl, "PEP0") or ""
        if "Method (CPMX" not in pep:
            yield "missing camera PEP resources"
            return
        entry = pep.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
        if entry.count('"PPP_RESOURCE_ID_LDO5_B"') != 2:
            yield "missing vote for an LDO outside its bank's range"
        rest = pep.split("Method (PPPM", 1)[-1].split("Method (", 1)[0]
        if '"PPP_RESOURCE_ID_LDO5_B"' not in rest:
            yield "voted for an LDO which is not listed"
        if '"PPP_RESOURCE_RANGE_INFO_LDO_B"' not in pep:
            yield "voted for an LDO whose bank has no range"

    cases.add("camss-phy-named-rail", phy_gap, phy_plan(3, 19200000), verify=named_rail)

    front = bus + "/camera@10"
    def front_plan(supplied):
        return present | {"CMSS.CPLN": [9, 1, 2, 0, 0, supplied, "cam_cc_cci_0_clk", 37500000,
                                        "cam_bist_mclk_cc_mclk3_clk", 19200000,
                                        "cam_bist_mclk_cc_mclk4_clk", 19200000],
                          "CMSS.CSUP": [2, 1, 4, 7, 19200000, 2, 4] if supplied else None}

    def serial_power(connected, order=("LDO10_B", "LDO1_D", "LDO2_G")):
        def verify(dsl, log):
            pep = device_block(dsl, "PEP0") or ""
            if "Method (CPMX" not in pep:
                yield "missing camera PEP resources"
                return
            entry = pep.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
            components = entry.split('"COMPONENT"')[1:]
            if ("mclk4" in entry) != connected:
                yield "the clock component does not go with the sensor"
            supply = [n for n, text in enumerate(components) if '"PSTATE_SET"' in text]
            if any("PPP_RESOURCE_ID_LDO" in text for n, text in enumerate(components) if n not in supply):
                yield "a component that the PEP moves by itself powers a sensor"
            if supply != ([4] if connected else []) or len(components) != (5 if connected else 3):
                yield f"wrong supply components {supply} of {len(components)}"
            if not connected or len(supply) != 1:
                return
            component = components[supply[0]]
            if re.findall(r'"(CLOCK|FOOTSWITCH|NPARESOURCE|BUSARB|ENTER|EXIT|[A-Z]+_FSTATE|(?:INIT|PREPARE|PRELOAD)_PSTATE)"',
                          component):
                yield "a supply component has what stops the PEP or powers a sensor unasked"
            if re.findall(r'"FSTATE",\s+(Zero|One)', component) != ["Zero", "One"]:
                yield "a supply component needs two empty idle states"
            # Follow DT regulator-names order on power-up, and reverse on power-down.
            steps = re.findall(r'"PSTATE",\s+(Zero|One)|"PPP_RESOURCE_ID_(LDO[^"]+)",\s+One,\s+\w+,\s+(Zero|One)|'
                               r'"DELAY",\s+Package \(0x01\)\s+\{\s+(\w+)|"ABANDON_PSTATE",\s+(Zero|One)', component)
            steps = ["".join(step) for step in steps]
            want = ["Zero"]
            for rail in reversed(order):
                want += [f"{rail}Zero", "One"]
            want.append("One")
            for rail in order:
                want += [f"{rail}One", "One"]
            want.append("Zero")
            if steps != want:
                yield f"wrong order of the sensor supplies {steps}"
        return verify

    def serial(*edits):
        def edit(dtb):
            fdtput(dtb, "-t", "s", front, "status", "okay")
            for change in edits:
                change(dtb)
        return edit

    def oscillator(dtb):
        fdtput(dtb, "-t", "u", front, "clocks", str(phandle(dtb, "/camera-clock")))

    two_links = {"CMSS": (r'(?s)I2cSerialBusV2 \(0x002F,.*?I2cSerialBusV2 \(0x0010,.*?0x00061A80,.*?GpioIo',)}
    cases.add("camss-serial", serial(), front_plan(1), resources=two_links, verify=serial_power(True))

    def serial_egpio(dtb):
        for name, pin, func, ph in (("se-sda", "gpio4", "qup2_se1_l0", "201"),
                                    ("se-scl", "gpio5", "qup2_se1_l1", "202")):
            node = f"{tlmm}/{name}"
            fdtput(dtb, "-c", node)
            fdtput(dtb, "-t", "x", node, "phandle", ph)
            fdtput(dtb, "-t", "s", node, "pins", pin)
            fdtput(dtb, "-t", "s", node, "function", func)
        fdtput(dtb, "-t", "s", bus, "pinctrl-names", "default")
        fdtput(dtb, "-t", "x", bus, "pinctrl-0", "201", "202")

    cases.add("camss-serial-egpio", serial(serial_egpio), front_plan(1), resources=two_links,
              steps=("_INI",), tables=(r"If \(\(P004 & 0x0800\)\)\s+\{\s+P004 \|= 0x1000\s+\}",
                                       r"If \(\(P005 & 0x0800\)\)\s+\{\s+P005 \|= 0x1000\s+\}"),
              verify=serial_power(True))

    def serial_order(dtb):
        fdtput(dtb, "-t", "s", front, "regulator-names", "cam_vana", "cam_vio", "cam_vdig")
        fdtput(dtb, "-t", "u", front, "rgltr-min-voltage", "2800000", "1800000", "1100000")
        fdtput(dtb, "-t", "u", front, "rgltr-max-voltage", "2800000", "1800000", "1100000")

    cases.add("camss-serial-order", serial(serial_order), front_plan(1), resources=two_links,
              verify=serial_power(True, ("LDO1_D", "LDO10_B", "LDO2_G")))

    def serial_bob(shared=False):
        def edit(dtb):
            serial_order(dtb)
            fdtput(dtb, "-c", "/front-bob-supply")
            fdtput(dtb, "-t", "s", "/front-bob-supply", "qcom,resource-name", "bobb1")
            fdtput(dtb, "-t", "s", "/front-bob-supply", "qcom,regulator-type", "pmic5-bob")
            fdtput(dtb, "-t", "u", "/front-bob-supply", "qcom,supported-modes", "0", "3", "4")
            fdtput(dtb, "-t", "u", "/front-bob-supply", "qcom,mode-threshold-currents", "0", "1000000", "2000000")
            fdtput(dtb, "-c", "/front-bob-supply/regulator")
            fdtput(dtb, "-t", "x", "/front-bob-supply/regulator", "phandle", "210")
            fdtput(dtb, "-t", "u", "/front-bob-supply/regulator", "regulator-min-microvolt", "3008000")
            fdtput(dtb, "-t", "u", "/front-bob-supply/regulator", "regulator-max-microvolt", "3960000")
            fdtput(dtb, "-t", "u", "/front-bob-supply/regulator", "qcom,init-voltage", "3328000")
            fdtput(dtb, "-t", "s", front, "regulator-names", "cam_vana", "cam_vio", "cam_vdig", "cam_bob")
            fdtput(dtb, "-t", "u", front, "rgltr-min-voltage", "2800000", "1800000", "1100000", "3008000")
            fdtput(dtb, "-t", "u", front, "rgltr-max-voltage", "2800000", "1800000", "1100000", "4000000")
            fdtput(dtb, "-t", "u", front, "rgltr-load-current", "150000", "150000", "150000", "2000000")
            fdtput(dtb, "-t", "x", front, "cam_bob-supply", "210")
            if shared:
                fdtput(dtb, "-c", "/audio-codec")
                fdtput(dtb, "-t", "s", "/audio-codec", "compatible", "qcom,wcd939x-codec")
                fdtput(dtb, "-t", "x", "/audio-codec", "cdc-vdd-mic-bias-supply", "210")
        return edit

    def serial_bob_verify(shared):
        def verify(dsl, log):
            pep = device_block(dsl, "PEP0") or ""
            entry = pep.split("Method (CPMX", 1)[1].split("Method (", 1)[0]
            component = entry.split('"COMPONENT"')[-1]
            if '"PPP_RESOURCE_ID_BUCK_BOOST1_B"' not in pep.split("Method (PPPM", 1)[1].split("Method (", 1)[0]:
                yield "PPPM does not list BUCK_BOOST1_B"
            steps = re.findall(
                r'"PSTATE",\s+(Zero|One)|'
                r'"PPP_RESOURCE_ID_(BUCK_BOOST1_B)",\s+0x0C,\s+0x0032C800,\s+(Zero|One),\s+0x07\s*\}|'
                r'"PPP_RESOURCE_ID_(LDO[^"]+)",\s+One,\s+\w+,\s+(Zero|One)|'
                r'"DELAY",\s+Package \(0x01\)\s+\{\s+(\w+)|"ABANDON_PSTATE",\s+(Zero|One)',
                component,
            )
            steps = ["".join(step) for step in steps]
            off = ["LDO2_GZero", "One", "LDO10_BZero", "One", "LDO1_DZero", "One"]
            if not shared:
                off += ["BUCK_BOOST1_BZero", "One"]
            on = ["BUCK_BOOST1_BOne", "One", "LDO1_DOne", "One", "LDO10_BOne", "One", "LDO2_GOne", "One"]
            want = ["Zero", *off, "One", *on, "Zero"]
            if steps != want:
                yield f"wrong BOB supply sequence {steps}"
        return verify

    cases.add("camss-serial-bob", serial(serial_bob(False)), front_plan(1), resources=two_links,
              verify=serial_bob_verify(False))
    cases.add("camss-serial-bob-shared", serial(serial_bob(True)), front_plan(1), resources=two_links,
              verify=serial_bob_verify(True))
    split_plan = present | {"CMSS.CPLN": [9, 1, 1, 0, 0, 0, "cam_cc_cci_0_clk", 37500000,
                                          "cam_bist_mclk_cc_mclk3_clk", 19200000], "CMSS.CSUP": None}
    for key, change, reason in (
        ("oscillator", oscillator, "camera@10: clock without a component, omitting the sensor"),
        ("address", prop(front, "reg", "128", "u"), "camera@10: invalid camera I2C address, omitting the sensor"),
    ):
        cases.add("camss-serial-" + key, serial(change), split_plan, resources=pmic,
                  verify=serial_power(False), warnings=(reason,))
    cases.add("camss-serial-no-bus", serial(lambda dtb: fdtput(dtb, "-d", bus, "reg")), split_plan, resources=no_pmic,
              verify=serial_power(False), warnings=("camera@10: unpublished camera bus, omitting the sensor",))
    # A disabled bus takes its clients with it, and must not take the other cameras.
    cases.add("camss-serial-disabled-bus", serial(prop(bus, "status", "disabled")), split_plan, resources=no_pmic,
              verify=serial_power(False), warnings=("i2c@888000: disabled camera bus",))
    cases.add("camss-serial-unpowered", serial(lambda dtb: fdtput(dtb, "-d", front, "cam_vana-supply")),
              front_plan(0), resources=pmic,
              warnings=("incomplete supplies", "camera@10: not powered by the platform, omitting its connection"))
    mainline.add("camss-external", external, cci_only, verify=shared_power(1))
    mainline.add("camss-both-masters", second_master, internal, verify=shared_power(2))
    mainline.add("camss-disabled-external", disabled_external, cci_only, verify=shared_power(1),
                 warnings=("unavailable sensor clock",))
    mainline.add("camss-invalid-external", invalid_external, cci_only, verify=shared_power(1),
                 warnings=("unavailable sensor clock",))
    mainline.add("camss-missing-active", lambda dtb: fdtput(dtb, "-d", camera, "pinctrl-0"),
                 cci_only, verify=shared_power(1), warnings=("invalid sensor pin state",))
    mainline.add("camss-shared-duplicate", prop(tlmm + "/cci1-default/sda-pins", "pins", "gpio113"),
                 present, verify=shared_power(0), warnings=("invalid CCI pin state",))
    mainline.add("camss-shared-incomplete", lambda dtb: fdtput(dtb, "-r", tlmm + "/cci1-sleep/scl-pins"),
                 present, verify=shared_power(0), warnings=("invalid CCI pin state",))
    cases.cases.extend(mainline.cases)
    for _, _, _, options in cases.cases:
        options["camera_pep"] = True
    cases.add("camss-pep-disabled", None, present, resources=pmic, verify=split_no_power)
    return cases.run()


def wcn_sequence(rails):
    """QPMX's WCN power-up: each rail at full power, the RF clock, then the enable line."""
    return [["PMICVREGVOTE", [f"PPP_RESOURCE_ID_{name}", kind, microvolt, 1, 7, 0]]
            for _, name, kind, microvolt in rails] + [
        ["PMICVREGVOTE", ["PPP_RESOURCE_ID_CXO_BUFFERS_RFCLK1_A", 6, 1]],
        ["DELAY", [1]],
        ["TLMMGPIO", [16, 1, 0, 1, 1, 3]],
        ["DELAY", [KIWI_POWER_UP_MS]],
    ]


def wcn_problems(qpmx, pppm, pprr, rails):
    if not qpmx:
        return ["no QPMX"]
    sequence = wcn_sequence(rails)
    on = qpmx[0][3][2:]
    problems = []
    if on[:len(sequence)] != sequence:
        problems.append(f"QPMX starts {on[:len(sequence)]!r}, expected {sequence!r}")
    if on[len(sequence):len(sequence) + 1] != [["FOOTSWITCH", ["gcc_pcie_0_gdsc", 1]]]:
        problems.append("QPMX has more before the PCIe footswitches")
    names = [entry[1][0] for entry in on if entry[0] == "PMICVREGVOTE"]
    problems += [f"QPMX votes {name}, which is on PMIC K" for name in names if name.endswith("_K")]
    problems += [f"PPPM lists {name[0]}, which is on PMIC K" for name in pppm or () if name[0].endswith("_K")]
    ranges = {pprr[i]: (pprr[i + 1], pprr[i + 2]) for i in range(0, len(pprr or ()) - 2, 3)}
    for name in names:
        if [name] not in (pppm or ()):
            problems.append(f"PPPM does not list {name}")
        rail = re.fullmatch(r"PPP_RESOURCE_ID_(SMPS|LDO)([0-9]+)_([A-Z])", name)
        bank = f"PPP_RESOURCE_RANGE_INFO_{rail[1]}_{rail[3]}" if rail else "PPP_RESOURCE_RANGE_INFO_CXO_BUFFERS_A"
        if bank not in ranges:
            problems.append(f"PPRR has no {bank} for {name}")
        elif rail and not int(rail[2]) <= int(re.search(r"([0-9]+)_[A-Z]$", ranges[bank][1])[1]):
            problems.append(f"PPRR {bank} ends before {name}")
    return problems


def wcn_bpmx_problems(bpmx, stnd, rails):
    if not bpmx:
        return ["no BPMX"]
    if "XMPB" not in (stnd or ()):
        return [f"STND is {stnd!r}, missing XMPB"]
    expected_on = [["PMICVREGVOTE", [f"PPP_RESOURCE_ID_{name}", kind, microvolt, 1, 7, 0]]
                   for _, name, kind, microvolt in rails] + [
        ["PMICVREGVOTE", ["PPP_RESOURCE_ID_CXO_BUFFERS_RFCLK1_A", 6, 1]],
    ]
    entry = bpmx[0]
    problems = []
    if entry[1] != r"\\_SB.BTH0":
        problems.append(f"BPMX path is {entry[1]!r}, expected {r'\\_SB.BTH0'!r}")
    if entry[3][2:] != expected_on:
        problems.append(f"BPMX D0 is {entry[3][2:]!r}, expected {expected_on!r}")
    if entry[4] != ["DSTATE", 3]:
        problems.append(f"BPMX D3 is {entry[4]!r}, expected ['DSTATE', 3]")
    return problems


def wcn_check(source, directory, dtb, rails=None, bpmx_rails=None, golden=None, expected=None, resources=None):
    log, dsl = generate(source, directory, dtb)
    paths = [f"\\_SB.PEP0.{name}" for name in ("QPMX", "PPPM", "PPRR")]
    if bpmx_rails is not None:
        paths += [r"\_SB.PEP0.BPMX", r"\_SB.PEP0.STND"]
    named = [f"\\_SB.{name}" for name in expected or ()]
    output = subprocess.check_output(["acpiexec", "-di", "-b", "; ".join(f"evaluate {path}" for path in paths + named),
                                      "DSDT.aml"], cwd=directory, text=True, stderr=subprocess.STDOUT)
    (directory / "evaluate.log").write_text(output)
    problems = [f"compiler: {line}" for line in log.splitlines() if re.search(r"\b(warning|error):", line)]
    for name, value in (expected or {}).items():
        if (actual := evaluate(output, f"\\_SB.{name}")) != value:
            problems.append(f"{name} is {actual!r}, expected {value!r}")
    for device, patterns in (resources or {}).items():
        block = device_block(dsl, device) or ""
        problems += [f"{device} has no resource matching {pattern!r}" for pattern in patterns
                     if not re.search(pattern, block)]
    if rails is not None:
        problems += wcn_problems(*(evaluate_tree(output, path) for path in paths[:3]), rails)
    if bpmx_rails is not None:
        problems += wcn_bpmx_problems(evaluate_tree(output, r"\_SB.PEP0.BPMX"),
                                      evaluate_tree(output, r"\_SB.PEP0.STND"), bpmx_rails)
    if golden is not None:
        digests = method_digests((directory / "DSDT.aml").read_bytes())
        (directory / "methods.digest").write_text("".join(f"{name} {digests.get(name)}\n" for name in PEP_METHODS))
        problems += [f"{name} is {digests.get(name)}, golden {value}" for name, value in golden.items()
                     if digests.get(name) != value]
    if problems:
        print(f"FAIL {directory.name}: " + "; ".join(problems))
        return 1
    print(f"PASS {directory.name}")
    return 0


def wcn(source, output):
    """QPMX powers the WCN from the vendor WLAN node, and the WCN7860's tables stay as they were."""
    cases = Cases(source, output, WCN_KIWI)
    cases.add("wcn7850-qpmx", None, rails=KIWI_RAILS, bpmx_rails=KIWI_RAILS)
    cases.add("wcn7850-bluetooth", None, expected={"BTH0._HID": "QCOMF18C"},
              resources={"BTH0": (r'UartSerialBusV2 \(0x0001C200,(?s:.*?)"\\\\_SB_\.UR15"',
                                  r'GpioIo \((?s:.*?)"\\\\_SB\.PM01",(?s:.*?)0x0010\s*\}',
                                  r'Name \(_DEP, Package \(0x03\)(?s:.*?)\\_SB\.PM01\s*\}\)')})

    def voltages(dtb):
        fdtput(dtb, "-t", "u", WCN_KIWI_NODE, "qcom,vdd-wlan-dig-config", "904000", "1000000", "0", "0", "1")
        fdtput(dtb, "-t", "u", WCN_KIWI_NODE, "qcom,vdd-wlan-config", "948000", "1000000", "0", "0", "1")
    cases.add("wcn7850-qpmx-dt-voltages", voltages, rails=tuple(
        (supply, name, kind, {"vdd-wlan-dig": 904000, "vdd-wlan": 948000}.get(supply, microvolt))
        for supply, name, kind, microvolt in KIWI_RAILS))
    golden = dict(line.split(" ", 1) for line in WCN_PEACH_GOLDEN.read_text().splitlines()
                  if line and not line.startswith("#"))
    peach = Cases(source, output, WCN_PEACH)
    peach.add("wcn7860-unchanged", None, golden=golden, expected={"BTH0._HID": "QCOMF18C"})
    failed = checked = 0
    for group in (cases, peach):
        for directory, dtb, arguments, keywords in group.cases:
            failed += wcn_check(source, directory, dtb, *arguments, **keywords)
            checked += 1
    return failed, checked


def usb(source, output):
    cases = Cases(source, output, USB_UCSI)
    ports = ("URS0.USB0.RHUB.PRT1._ADR", "URS0.USB0.RHUB.PRT2._ADR", "URS0.UFN0.RHUB.PRT2._ADR")

    def high_speed(dtb):
        fdtput(dtb, "-t", "s", USB_NODE, "maximum-speed", "high-speed")

    def phy_names(*names):
        def edit(dtb):
            subprocess.run(["fdtput", "-d", str(dtb), USB_NODE, "maximum-speed"], check=True)
            fdtput(dtb, "-t", "s", USB_NODE, "phy-names", *names)
        return edit

    def two_phys(dtb):
        subprocess.run(["fdtput", "-d", str(dtb), USB_NODE, "maximum-speed"], check=True)
        fdtput(dtb, "-t", "u", USB_NODE, "usb-phy", "1", "2")

    cases.add("usb-super-speed", None, dict(zip(ports, (1, 2, 2))))
    cases.add("usb-high-speed", high_speed, dict(zip(ports, (1, None, None))))
    cases.add("usb-usb3-phy", phy_names("usb2-phy", "usb3-phy"), dict(zip(ports, (1, 2, 2))))
    cases.add("usb-usb2-phy-only", phy_names("usb2-phy"), dict(zip(ports, (1, None, None))))
    cases.add("usb-two-phys", two_phys, dict(zip(ports, (1, 2, 2))))
    return cases.run()


def ucsi(source, output):
    cases = Cases(source, output, USB_UCSI)
    cases.add("ucsi-link-up", None, {"UCSI._STA": 0x0f, "PMGK.LGEN": 1},
              steps=["PMGK.LKST 1"], environment=MAILBOX)
    cases.add("ucsi-link-repeated", None, {"UCSI._STA": 0x0f, "PMGK.LGEN": 1},
              steps=["PMGK.LKST 1", "PMGK.LKST 1"], environment=MAILBOX)
    cases.add("ucsi-link-lost", None, {"UCSI._STA": 0, "PMGK.LGEN": 2, "UCSI.OPMW": 0},
              steps=["PMGK.LKST 1", "PMGK.LKST 0"], environment=MAILBOX)
    cases.add("ucsi-link-restored", None, {"UCSI._STA": 0x0f, "PMGK.LGEN": 3},
              steps=["PMGK.LKST 1", "PMGK.LKST 0", "PMGK.LKST 1"], environment=MAILBOX)
    cases.add("ucsi-down-at-start", None, {"UCSI._STA": 0, "PMGK.LGEN": 0, "UCSI.OPMR": 0},
              environment=MAILBOX)
    cases.add("ucsi-no-mailbox", None, {"UCSI._STA": None, "PMGK.LGEN": None},
              warnings=["no mailbox page for UCSI"])
    return cases.run()


def dispatch(source, output):
    directory = output / "dispatch"
    directory.mkdir(parents=True, exist_ok=True)
    dt = source / "kernel/drivers/base/acpi/dt"
    fdt = source / "libs/libfdt/upstream/libfdt"
    drivers = subprocess.check_output(["make", "-s", "-f", source / "kernel/drivers/acpi.mk", "ACPI_DT_HOST=1",
                                       "acpi-sources"], cwd=source, text=True).split()
    sources = [DISPATCH, source / "utils/test-of-host.c",
               *sorted(p for p in dt.glob("*.c") if p.name not in ("provider.c", "dispatch.c")),
               *(source / driver for driver in drivers), source / "kernel/firmware/acpi/aml/bytes.c",
               source / "kernel/firmware/acpi/supply-ready.c", source / "kernel/firmware/machine/validate.c", *(fdt / name for name in LIBFDT)]
    binary = directory / "dispatch-selftest"
    panels = directory / "panels.o"
    subprocess.run([os.environ.get("CC", "cc"), f"-Wa,-I{source}", "-c", "-o", panels,
                    source / "kernel/drivers/interaction/display/qcom/panels.S"], check=True)
    build = subprocess.run([os.environ.get("CC", "cc"), "-O1", "-ffunction-sections", "-fdata-sections", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-sign-compare", "-Wno-unused-variable", "-fshort-wchar",
                            "-DACPI_DT_HOST", "-DMACHINE_DESCRIPTION_HOST", "-include", str(source / "utils/of-host.h"),
                            f"-I{source / 'include'}", "-idirafter", str(source / "include/stdc"), f"-I{fdt}", f"-I{dt}", "-Wl,--gc-sections", "-o", binary,
                            *sources, panels], text=True, capture_output=True)
    (directory / "build.log").write_text(build.stdout + build.stderr)
    if build.returncode:
        print(f"FAIL dispatch: build failed, see {directory / 'build.log'}")
        return 1, 1
    tree = directory / "dispatch.dtb"
    subprocess.run(["dtc", "-q", "-o", tree, DISPATCH_TREE], check=True)
    run = subprocess.run([binary, tree], text=True, capture_output=True)
    (directory / "run.log").write_text(run.stdout + run.stderr)
    results = [line for line in run.stdout.splitlines() if line.startswith(("PASS ", "FAIL "))]
    for line in results:
        print(f"{line.split(':')[0].replace(' ', ' dispatch-', 1)}{line[line.index(':'):]}")
    failures = sum(line.startswith("FAIL ") for line in results) + (run.returncode not in (0, 1))
    return failures, max(len(results), 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--source", type=Path, default=TOP, help="generator source tree")
    args = parser.parse_args()
    source = args.source.resolve()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    failures = checks = 0
    for group in (dispatch, subsystem, touchscreen, backlight, amplifier, handheld, haptics, camss, wcn, usb, ucsi):
        failed, run = group(source, output)
        failures += failed
        checks += run
    print(f"{checks} checks, {failures} failures")
    return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
