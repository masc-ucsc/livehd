#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check BSYN's default cover search on a long, single-load flop-to-ICG path."""
import json
import math
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import seq_library

root = Path(os.environ["TEST_TMPDIR"])
lib, _ = seq_library(root)
source = Path("lhd/tests/clock_gate_depth.v")
sdc = root / "clock.sdc"
# Once the clock is met the search is over and only area counts, so take one that a path of 20 gates does not meet.
sdc.write_text("create_clock -period 1.5 -name clk [get_ports clk]\n"
               "set_input_delay -clock clk 0.3 [get_ports {request decision d start}]\n"
               "set_output_delay -clock clk 0.1 [all_outputs]\n")


def run(tag, *args):
    report = root / (tag + ".json")
    cmd = ["lhd/lhd", *args, "--workdir", root / tag, "--result-json", report]
    subprocess.run(cmd, check=True)
    return json.loads(report.read_text())


def lg(name):
    return "lg:" + str(root / name)


def synth(tag, *options):
    result = run(tag, "synth", source, "--top", source.stem, "--set", "synth.mapper=bsyn",
                 "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
                 "--set", "synth.clock.report=true", "--stats", "--emit-dir", lg(tag + "_lg"), *options)
    stats = result["qor"]["bsyn"]
    control, = stats["clock_controls"]
    gate = control["selected"]
    assert gate["kind"] == "icg" and gate["fanout"] == 1 and gate["checks_complete"], gate
    assert gate["hold_ps"] >= 0, gate
    print(tag, gate["path"]["depth"], "gates", gate["setup_ps"], "ps setup", stats["selected"]["cell_area"], "area")
    return stats, gate


stats, gate = synth("default")
design, = json.loads((root / "default/synth/timing.json").read_text())["designs"]
path = design["path"]
assert path[0]["pin"].endswith(":CLK") and path[1]["pin"].endswith(":Q"), path[:2]
assert path[-1]["pin"].endswith(":GATE"), path[-1]
assert gate["path"]["depth"] <= 20 and gate["setup_ps"] >= 0, gate
assert stats["selected"]["wns_ps"] >= stats["baseline"]["wns_ps"], stats

# Exercise each opportunity independently. The reference still has the serial list.
disable_tree = "compile.aegraph.rules_disable=mux_priority_tree"
_, early = synth("early", "--set", "synth.covers=false")
late_stats, late = synth("late", "--set", disable_tree)
for check in (early, late):
    assert check["path"]["depth"] <= 20 and check["setup_ps"] >= 0, check

# A larger trial has to respect the original area limit, even on this critical path.
cap = math.ceil(late_stats["baseline"]["cell_area"])
capped, _ = synth("capped", "--set", f"synth.backsynth.max_area={cap}")
assert capped["selected"]["cell_area"] <= cap, capped

run("models", "pass", "liberty", "gensim", lib, "--emit-dir", lg("cells"))
run("input", "compile", source, "--top", source.stem, "--set", disable_tree, "--emit-dir", lg("ref"))
for tag in ("default", "early", "late"):
    proof = run("proof_" + tag, "lec", "--ref", lg("ref"), "--impl", lg(tag + "_lg"), "--lib", lg("cells"),
                "--top", source.stem, "--set", "formal.effort=proof", "--set", disable_tree)
    assert proof["lec"]["verdict"] == "proven-full" and not proof["lec"]["bounded"], proof
