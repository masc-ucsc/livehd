#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Force a checked gate below the twelve worst setup endpoints and revisit it."""
import json
import math
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import lib_cell, seq_library

# Exercise one shared priority gate. A 16-bit minimum keeps the four 8-bit lane selects on D.
root = Path(os.environ["TEST_TMPDIR"])
lib, _ = seq_library(root)
top = "clock_gate_priority"
source = root / (top + ".v")
# Only the data competition changes from the single-bank fixture.
bank = (Path("lhd/tests") / source.name).read_text()
bank = bank.replace("input clk,", "input [15:0] traffic, output reg [15:0] sampled, input clk,")
source.write_text(bank.replace("ready <= early;", "ready <= early;\n    sampled <= traffic ^ d[15:0];"))
sdc = root / "traffic.sdc"
sdc.write_text("create_clock -period 2 -name clk [get_ports clk]\n"
               "set_input_delay -clock clk 0.30 [get_ports {early lane request decision d rst}]\n"
               "set_input_delay -clock clk 1.95 [get_ports late]\n"
               "set_input_delay -clock clk 3.95 [get_ports traffic]\n"
               "set_output_delay -clock clk 0.10 [all_outputs]\n")


def run(tag, *args):
    report = root / (tag + ".json")
    cmd = ["lhd/lhd", *args, "--workdir", root / tag, "--result-json", report]
    # Keep the priority chain serial until the clock-balance trial.
    cmd.extend(["--set", "compile.aegraph.rules_disable=mux_priority_tree"])
    if args[0] == "synth":
        cmd.extend(["--set", "pass.backsynth.topology=xag"])
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert proc.returncode == 0, (cmd, proc.stderr[-1200:], proc.stdout[-1200:])
    return json.loads(report.read_text())


def lg(name):
    return "lg:" + str(root / name)


def synth(tag, priority=False, predict=False, library=lib, balance=False):
    # Hold the mapped data tree fixed when comparing the predicted clock
    # reserve with the ideal clock. Both runs must use the same gate path.
    mapped = lg(tag + "_lg")
    result = run(tag, "synth", source, "--reader", "slang", "--top", top,
                 "--set", f"synth.liberty={library}", "--set", f"synth.sdc={sdc}",
                 "--set", "synth.mapper=bsyn", "--set", "synth.fanout.max=28", "--set", "synth.covers=false", "--set", "synth.clock.gate=true",
                 "--set", "synth.clock.gate_min_bits=16", "--set", "synth.clock.report=true",
                 "--set", "synth.backsynth.clock_balance=" + str(balance).lower(),
                 "--set", "synth.backsynth.clock_priority=" + str(priority).lower(),
                 "--set", "synth.backsynth.predict_clock=" + str(predict).lower(),
                 "--set", "lhd.incremental=false", "--stats", "--emit-dir", mapped)
    proof = run(tag + "_proof", "lec", "--ref", lg("ref"), "--impl", mapped, "--lib", lg("cells"),
                "--top", top, "--set", "formal.effort=proof")
    assert proof["lec"]["verdict"] == "proven-full" and not proof["lec"]["bounded"], proof
    stats = result["qor"]["bsyn"]
    control, = stats["clock_controls"]
    assert stats["calls"] <= stats["call_limit"]
    return stats, control


run("models", "pass", "liberty", "gensim", lib, "--emit-dir", lg("cells"))
run("input", "compile", source, "--reader", "slang", "--top", top, "--emit-dir", lg("ref"))
base, skipped = synth("baseline")
first, reached = synth("priority", priority=True)
assert skipped["seed"]["rank"] > 12 and not skipped["visits"] and not skipped["trials"], skipped
assert reached["seed"] == skipped["seed"] and reached["promoted"], reached
assert reached["eligible_visits"] and reached["trials"], reached
assert first["call_limit"] == base["call_limit"]
assert first["selected"]["timed_endpoints"] == base["selected"]["endpoints"]
for check in (reached["seed"], reached["selected"]):
    assert check["setup"] == check["hold"] == "timed" and check["setup_edge"] == "rise", check
    assert check["checks_complete"], check
    assert check["path"]["depth"] >= 16 and check["path"]["region_crossings"] >= 1
    assert math.isclose(check["path"]["required_ps"] - check["path"]["arrival_ps"], check["setup_ps"], abs_tol=0.01)
    assert math.isclose(check["minimum"]["arrival_ps"] - check["minimum"]["required_ps"], check["hold_ps"], abs_tol=0.01)

# The precomputed response improves the gate but its area increases wire
# delays on the sixteen worse endpoints. Retain the original implementation.
balanced, guarded = synth("balanced", balance=True)
assert guarded["promoted"] and balanced["clock_balance_trials"] > 0
assert not balanced["clock_balance_commits"] and balanced["selected"] == first["selected"]
assert balanced["call_limit"] == first["call_limit"]

_, predicted = synth("predicted", priority=True, predict=True)
seed = predicted["seed"]
reserve = seed["insertion_reserve_ps"]
assert reserve > 0 and reached["seed"]["insertion_reserve_ps"] == 0
assert math.isclose(seed["setup_ps"] + reserve, reached["seed"]["setup_ps"], abs_tol=0.01)
assert seed["hold_ps"] == reached["seed"]["hold_ps"]

# Remove the hold group only from each ICG enable. Other data checks stay finite.
incomplete = root / "no_hold.lib"
text = lib.read_text()
for cell_name in ("dlclkp_1", "sdlclkp_1"):
    cell = lib_cell(text, "sky130_fd_sc_hd__" + cell_name)
    pos = cell.index('timing_type : "hold_rising"')
    text = text.replace(cell, cell[:cell.rindex("timing ()", 0, pos)] + cell[cell.index("}", pos) + 1:])
incomplete.write_text(text)
blocked, missing = synth("missing", priority=True, library=incomplete)
assert missing["seed"]["setup"] == "timed" and missing["seed"]["hold"] == "missing_arc", missing
assert missing["seed"]["hold_ps"] is None and missing["seed"]["minimum"] is None
assert blocked["budget_reason"] == "incomplete_clock_checks" and not blocked["trials"] and not blocked["commits"]

blocked, _ = synth("missing_balance", balance=True, library=incomplete)
assert blocked["budget_reason"] == "incomplete_clock_checks" and not blocked["clock_balance_trials"]

# A finite hold slack on the opposite edge does not cover the closing edge.
opposite = root / "opposite.lib"
text = lib.read_text()
for cell_name in ("dlclkp_1", "sdlclkp_1"):
    cell = lib_cell(text, "sky130_fd_sc_hd__" + cell_name)
    text = text.replace(cell, cell.replace('timing_type : "hold_rising"', 'timing_type : "hold_falling"'))
opposite.write_text(text)
blocked, mismatch = synth("mismatch", predict=True, library=opposite)
check = mismatch["seed"]
assert check["setup_edge"] == "rise" and check["minimum"]["edge"] == "fall", check
assert not check["checks_complete"] and blocked["budget_reason"] == "incomplete_clock_checks", blocked
assert not blocked["trials"] and not blocked["commits"]

# The same wrong edge on both checks is still the opening edge of a
# latch_posedge ICG. The Liberty function and sequential proof are unchanged.
wrong_pair = root / "wrong_pair.lib"
for cell_name in ("dlclkp_1", "sdlclkp_1"):
    cell = lib_cell(text, "sky130_fd_sc_hd__" + cell_name)
    text = text.replace(cell, cell.replace('timing_type : "setup_rising"', 'timing_type : "setup_falling"'))
wrong_pair.write_text(text)
blocked, mismatch = synth("wrong_pair", priority=True, library=wrong_pair)
check = mismatch["seed"]
assert check["setup_edge"] == check["minimum"]["edge"] == "fall", check
assert not check["checks_complete"] and blocked["budget_reason"] == "incomplete_clock_checks"
assert not blocked["trials"] and not blocked["commits"]
