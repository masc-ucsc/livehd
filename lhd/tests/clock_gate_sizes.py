#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""synth.clock.tree.gate_sizes: the clock planner chooses the size of the clock gates together with the stages behind them. The report, the
layout and the netlist then name the same cells, every register keeps its gate, and the netlist keeps its function."""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from clock_fixture import library

root = Path(os.environ["TEST_TMPDIR"])
lib, tech, lef = library(root, more=("BUF_X4", "CG_X4", "CG_X8"))
banks, width = 3, 8
source = root / "top.v"
source.write_text(
    f"module top(input clk, input [{banks - 1}:0] en, input [{banks * width - 1}:0] d, output reg [{banks * width - 1}:0] q);\n"
    "  always @(posedge clk) begin\n"
    + "".join(f"    if (en[{b}]) q[{b * width} +: {width}] <= d[{b * width} +: {width}];\n" for b in range(banks))
    + "  end\nendmodule\n"
)
sdc = root / "clock.sdc"
sdc.write_text("create_clock -name clk -period 0.3 [get_ports clk]\n")
options = [
    f"synth.liberty={lib}",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    "synth.place=true",
    "synth.place.utilization=0.30",
    "synth.place.iterations=60",
    "synth.place.grid.density=8",
    "synth.clock.tree=true",
    "synth.route=true",
    "lhd.jobs=1",
]


def lhd(tag, *words, fail=False):
    report = root / f"{tag}.json"
    run = subprocess.run(["lhd/lhd", *words, "--result-json", report, "-q"], text=True, capture_output=True)
    assert report.is_file(), (tag, run.returncode, run.stderr[-2000:])
    value = json.loads(report.read_text())
    assert (run.returncode != 0) == fail, (tag, value.get("error", {}).get("message", "")[:1000], run.stderr[-2000:])
    return value


def synthesize(tag, *changes, fail=False):
    words = [word for option in [*options, *changes] for word in ("--set", "synth.clock.tree." + option if option in changes else option)]
    files = ("--emit-dir", f"lg:{root}/{tag}_net", "--emit-dir", f"def:{root}/{tag}_def")
    return lhd(tag, "synth", source, "--top", "top", "--workdir", root / tag, *files, *words, fail=fail)


def clock_cells(tag):
    """Of each clock gate its master before and after the clock tree, and the number of buffers in the tree."""
    report = json.loads((root / tag / "synth/place/pcrs_clock.json").read_text())
    layout = (root / f"{tag}_def/out.def").read_text()
    masters = dict(re.findall(r"^\s*- (\S+) (\S+)", re.search(r"^COMPONENTS.*?^END COMPONENTS", layout, re.M | re.S)[0], re.M))
    driver = {}  # of each input pin
    for net in re.search(r"^NETS.*?^END NETS", layout, re.M | re.S)[0].split(";"):
        pins = re.findall(r"\(\s*(\S+)\s+(\S+)\s*\)", net)
        (source_cell,) = [cell for cell, pin in pins if pin in ("Y", "Q") or (cell, pin) == ("PIN", "clk")] or [None]
        driver |= {pin: source_cell for pin in pins if pin[0] != source_cell}
    gates = {}
    for network in report["networks"]:
        cell = network["source_instance"]
        if masters.get(cell, "").startswith("CG_"):
            assert masters[cell] == network["source_master"], network
            gates[cell] = (network.get("netlist_master", network["source_master"]), network["source_master"])
    behind = {}
    for cell, master in masters.items():
        if master.startswith("FD_"):
            at = driver[cell, "K"]
            while masters[at].startswith("BUF_"):
                at = driver[at, "A"]
            behind.setdefault(at, []).append(int(re.search(r"\[(\d+)\]", cell)[1]) // width)
    assert set(behind) == set(gates) and sorted(map(sorted, behind.values())) == [[b] * width for b in range(banks)], behind
    return gates, sum(cell.startswith("__pcrs_clk") for cell in masters)


lhd("models", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/models")
lhd("ref", "compile", source, "--top", "top", "--emit-dir", f"lg:{root}/ref")
buffers = {}
for tag, sizes in (("plain", "false"), ("sized", "true")):
    route = synthesize(tag, "fast_trunk=true", f"gate_sizes={sizes}")["qor"]["place"]["route"]
    assert route["complete"] and not (route["unrouted"] or route["findings"]), route
    gates, buffers[tag] = clock_cells(tag)
    assert all(before == "CG_X1" and (after != before) == (sizes == "true") for before, after in gates.values()), gates
    proof = lhd(tag + "_lec", "lec", "--ref", f"lg:{root}/ref", "--impl", f"lg:{root}/{tag}_net", "--top", "top", "--lib", f"lg:{root}/models",
                "--set", "formal.effort=proof")["lec"]
    assert proof["verdict"] == "proven-full" and not proof["bounded"], proof
# The larger gates drive their registers without the buffer that each of the small ones needs.
assert buffers["sized"] == buffers["plain"] - banks, buffers

for tag, why, *changes in (
    ("alone", "needs synth.clock.tree.fast_trunk", "fast_trunk=false", "gate_sizes=true"),
    ("search", "cannot be combined with a search", "fast_trunk=true", "gate_sizes=true", "gate_merge_trials=1"),
):
    refused = synthesize(tag, *changes, fail=True)["error"]
    assert refused["class"] == "usage" and why in refused["message"], refused
