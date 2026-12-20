#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Exercise a timed, editable gate cone with a competing ordinary data sink."""
import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import lib_cell, seq_library

# Exercise one shared priority gate. A 16-bit minimum keeps the four 8-bit lane selects on D.
root = Path(os.environ["TEST_TMPDIR"])
lib, _ = seq_library(root)
source = Path("lhd/tests/clock_gate_priority.v")
lhd = Path("lhd/lhd")


def run(tag, *args, work=None):
    report = root / (tag + ".json")
    cmd = [lhd, *args, "--workdir", root / (work or tag), "--result-json", report]
    # Keep the serial cone for the mapped clock-balance and replay checks.
    cmd.extend(["--set", "compile.aegraph.rules_disable=mux_priority_tree"])
    if args[0] == "synth":
        cmd.extend(["--set", "pass.backsynth.topology=xag"])
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert proc.returncode == 0, (cmd, proc.stderr[-1200:], proc.stdout[-1200:])
    return json.loads(report.read_text()), proc.stderr


def lg(name):
    return "lg:" + str(root / name)


run("models", "pass", "liberty", "gensim", lib, "--emit-dir", lg("cells"))
run("input", "compile", source, "--reader", "slang", "--top", source.stem, "--emit-dir", lg("ref"))
sdc = root / "late.sdc"
sdc.write_text("create_clock -period 2 -name clk [get_ports clk]\n"
               "set_input_delay -clock clk 0.30 [get_ports {early lane request decision d rst}]\n"
               "set_input_delay -clock clk 1.95 [get_ports late]\n"
               "set_output_delay -clock clk 0.10 [all_outputs]\n")
for tag, rounds in (("seed", 0), ("search", 4)):
    mapped = lg(tag + "_lg")
    result, log = run(tag, "synth", source, "--reader", "slang", "--top", source.stem,
                      "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn",
                      "--set", f"synth.backsynth.rounds={rounds}", "--set", "synth.covers=false",
                      "--set", "synth.clock.gate=true", "--set", "synth.clock.gate_min_bits=16",
                      "--set", "synth.clock.report=true", "--set", "lhd.incremental=false",
                      "--stats", "--emit-dir", mapped, "-d", "backward-trial")
    reports = root / tag / "synth"
    gate, = json.loads((reports / "pcrs_clock_structure.json").read_text())["gating_functions"]
    assert gate["flop_clock_pins"] == 32 and gate["enable"]["kind"] == "wire", gate
    design, = json.loads((reports / "timing.json").read_text())["designs"]
    assert design["constraints_complete"] and design["timing_cells_complete"]
    stats = result["qor"]["bsyn"]
    control, = stats["clock_controls"]
    assert control["seed"]["rank"] == 1 and control["pin"].endswith(":GATE")
    assert control["seed"]["clock"] == "clk" and control["seed"]["hold"] == "timed"
    assert control["seed"]["insertion_reserve_ps"] == 0
    score = stats["selected"]
    assert score["endpoints"] == score["timed_endpoints"] > 0
    if not rounds:
        path = design["path"]
        assert path[0]["pin"] == "late" and path[-1]["pin"].endswith(":GATE"), path
        assert path[-2]["pin"] == gate["enable"]["pin"], path[-2:]
        seed_cells = {p["pin"].split(":")[0].split(".")[-1] for p in path if p["pin"].endswith(":Y")}
        assert len(seed_cells) >= 16 and design["wns"] < 0
        assert control["seed"]["path"]["depth"] == len(seed_cells)
        assert control["seed"] == control["selected"] and not control["visits"]
        seed = score["wns_ps"]
    else:
        # Compare the same seed and identify actual trials in its measured
        # control path. A design-wide trial count could refer to data alone.
        assert abs(seed - stats["seed"]["wns_ps"]) < 0.01
        roots = set(re.findall(r" root (\S+) cone ", log))
        assert seed_cells & roots, (seed_cells, roots)
        assert control["eligible_visits"] and control["accepted"] and control["rejected"], control
        assert control["selected"]["setup_ps"] > control["seed"]["setup_ps"]
        assert control["selected"]["hold_ps"] >= 0
        assert score["wns_ps"] >= seed - 0.01, stats
        print(f"gate cone trials at {len(seed_cells & roots)} cells, setup WNS {seed:.2f} to {score['wns_ps']:.2f} ps")
    proof, _ = run("proof_" + tag, "lec", "--ref", lg("ref"), "--impl", mapped, "--lib", lg("cells"),
                   "--top", source.stem, "--set", "formal.effort=proof")
    assert proof["lec"]["verdict"] == "proven-full" and not proof["lec"]["bounded"], proof

# The default and gate-first orders coincide for this design. Identical
# mapping is intentional here. A cache hit must depend on the recipe.
def reuse(tag, priority, predict, balance=False, library=lib, cap=0):
    result, _ = run(tag, "synth", source, "--reader", "slang", "--top", source.stem,
                    "--set", f"synth.liberty={library}", "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn",
                    "--set", "synth.covers=false", "--set", "synth.clock.gate=true", "--set", "synth.clock.gate_min_bits=16",
                    "--set", "synth.clock.report=true", "--set", "lhd.incremental=true",
                    "--set", "synth.backsynth.clock_priority=" + str(priority).lower(),
                    "--set", "synth.backsynth.clock_balance=" + str(balance).lower(),
                    "--set", f"synth.backsynth.max_area={cap}",
                    "--set", "synth.backsynth.predict_clock=" + str(predict).lower(), "--stats",
                    "--emit-dir", lg(tag + "_lg"), work="shared")
    if balance:
        proof, _ = run("proof_" + tag, "lec", "--ref", lg("ref"), "--impl", lg(tag + "_lg"), "--lib", lg("cells"),
                       "--top", source.stem, "--set", "formal.effort=proof")
        assert proof["lec"]["verdict"] == "proven-full" and not proof["lec"]["bounded"], proof
    stats = result["qor"]["bsyn"]
    check, = stats["clock_controls"]
    assert bool(check["selected"]["insertion_reserve_ps"]) == predict, check
    return stats


for name, priority, predict in (("normal", False, False), ("first", True, False), ("reserve", True, True)):
    cold = reuse(name, priority, predict)
    assert cold["stored"] and not cold["replayed"], cold
    for suffix in ("_repeat", "_warm"):
        warm = reuse(name + suffix, priority, predict)
        assert warm["replayed"] == cold["stored"] and warm["calls"] < cold["calls"], warm
        assert warm["clock_controls"][0]["selected"] == cold["clock_controls"][0]["selected"], warm
assert reuse("restore", False, False)["replayed"]

# A clock-directed priority rewrite must leave the shared observation,
# register transitions and all endpoint checks intact, including on replay.
unbalanced = json.loads((root / "first.json").read_text())["qor"]["bsyn"]
balanced = reuse("balanced", True, False, balance=True)
assert balanced["clock_balance_commits"] and balanced["stored"] and not balanced["replayed"]
assert balanced["calls"] <= balanced["call_limit"] == unbalanced["call_limit"]
assert balanced["seed"] == unbalanced["seed"]
assert balanced["selected"]["timed_endpoints"] == unbalanced["selected"]["endpoints"]
assert balanced["selected"]["wns_ps"] > unbalanced["selected"]["wns_ps"]
control, = balanced["clock_controls"]
assert control["selected"]["path"]["depth"] < control["seed"]["path"]["depth"] // 2
assert control["selected"]["setup_ps"] > control["seed"]["setup_ps"] + 1000
assert control["selected"]["hold_ps"] > 0 and control["selected"]["checks_complete"]
for repeat in ("repeat", "warm"):
    cached = reuse("balanced_" + repeat, True, False, balance=True)
    assert cached["replayed"] == balanced["stored"] and cached["selected"] == balanced["selected"]
    assert cached["calls"] < balanced["calls"] and not cached["clock_balance_trials"]
assert reuse("prior_again", True, False)["selected"] == unbalanced["selected"]
limit = unbalanced["selected"]["cell_area"] + 1
capped = reuse("capped", True, False, balance=True, cap=limit)
assert not capped["clock_balance_commits"] and capped["selected"]["cell_area"] <= limit

# Prove the Boolean dual and the single-gate-family fallback independently.
for family, drop in (("only_nand", "nor2_1"), ("only_nor", "nand2_1")):
    restricted = root / (family + ".lib")
    text = lib.read_text()
    restricted.write_text(text.replace(lib_cell(text, "sky130_fd_sc_hd__" + drop), ""))
    result = reuse(family, False, False, balance=True, library=restricted)
    assert result["clock_balance_commits"] and result["calls"] <= result["call_limit"]
    check, = result["clock_controls"]
    assert check["selected"]["path"]["depth"] < check["seed"]["path"]["depth"] // 2
