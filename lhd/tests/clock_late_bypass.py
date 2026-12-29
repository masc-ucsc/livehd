#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A clock tree built after the global route replaces the buffers that the netlist has on its clock."""

import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
banks, width = 4, 16
source = root / "top.v"
source.write_text(
    f"module top(input clk, input [{banks * width - 1}:0] a, output [{banks * width - 1}:0] p);\n"
    f"  wire [{banks * width - 1}:0] q;\n  wire [{banks - 1}:0] ck;\n"
    + "".join(f"  B17 bank{b}(.A(clk), .Y(ck[{b}]));\n" for b in range(banks))
    + "".join(
        f"  FD first{i}(.D(a[{i}]), .K(ck[{i // width}]), .Q(q[{i}]));\n  FD second{i}(.D(q[{i}]), .K(clk), .Q(p[{i}]));\n"
        for i in range(banks * width)
    )
    + "endmodule\n"
)
sdc = root / "clock.sdc"
sdc.write_text("create_clock -name clk -period 0.3 [get_ports clk]\n")
options = (
    f"synth.liberty={tech}/cells.lib",
    f"synth.lef={tech}/tech.lef,{tech}/cells.lef",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    "synth.input_mapped=true",
    "synth.place=true",
    "synth.place.iterations=60",
    "synth.place.grid.density=8",
    "synth.route=true",
    "synth.clock.tree=true",
    "synth.clock.tree.bypass_buffers=true",
    "synth.clock.tree.after_gr=true",
    "lhd.jobs=1",
)
report, work = root / "synth.json", root / "work"
command = ["lhd/lhd", "synth", source, "--top", "top", "--until", "global_router", "--workdir", work, "--result-json", report, "-q"]
run = subprocess.run([*command, *(word for option in options for word in ("--set", option))], text=True, capture_output=True)
assert run.returncode == 0, (json.loads(report.read_text()).get("error") if report.exists() else run.returncode, run.stderr[-2000:])

value = json.loads(report.read_text())
assert value["qor"]["place"]["global_route"]["verdict"] == "passed", value["qor"]["place"]["global_route"]
tree = json.loads((work / "synth/place/pcrs_clock.json").read_text())
assert tree["bypassed_buffers"] == [f"bank{b}" for b in range(banks)], tree["bypassed_buffers"]
layout = (work / "synth/place/out.def").read_text()
assert not re.search(r"^\s*- bank\d ", layout, re.M)
clocked = [
    cell
    for net in re.search(r"^NETS.*?^END NETS", layout, re.M | re.S)[0].split(";")
    for cell, pin in re.findall(r"\(\s*(\S+)\s+(\S+)\s*\)", net)
    if pin == "K"
]
assert sorted(clocked) == sorted(f"{stage}{i}" for stage in ("first", "second") for i in range(banks * width)), clocked
