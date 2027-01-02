#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Qualify a shared priority enable, its observed value and the ungated implementation."""

import json
import os
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import clock_placement, seq_library

# Exercise one shared priority gate. A 16-bit minimum keeps the four 8-bit lane selects on D.
root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
source = Path("lhd/tests/clock_gate_priority.v").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
sdc = root / "priority.sdc"
# In the policy case the early inputs must still fail hold after the
# last-resort start-net repair unless the repair can spend setup slack.
# The later clock of the plain trunk needs that much repair.
# In the other one the late input must have the worst path, by a clear margin,
# or the search has nothing to compare the gate with.
early_delay, late_delay = ("0.14", "1.95") if sys.argv[1:] == ["policy"] else ("0.30", "1.85")
sdc.write_text(
    "create_clock -period 2.9 -name clk [get_ports clk]\n"
    f"set_input_delay -clock clk {early_delay} [get_ports {{early lane request decision d rst}}]\n"
    f"set_input_delay -clock clk {late_delay} [get_ports late]\n"
    "set_output_delay -clock clk 0.10 [all_outputs]\n"
)
settings = [
    # The fallback policy needs a serial priority path that fails its first physical trial.
    "compile.aegraph.rules_disable=mux_priority_tree",
    "pass.bsyn.topology=xag",
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.clock.gate_min_bits=16",
    "synth.clock.tree.leaf_pull=1",
    "synth.clock.tree.after_gr=false",
    *(["synth.clock.tree.fast_trunk=false"] if sys.argv[1:] == ["policy"] else []),
    "synth.covers=false",
    # The trials below depend on the cells a timing-first search leaves: no slack is traded for area once setup is met.
    "synth.backsynth.delay_exponent=inf",
    *clock_placement(28 if sys.argv[1:] == ["policy"] else 16),
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    # Give the policy trial enough repair margin to clear the reserve after routing.
    "synth.dr.hold_target_percent=1.5" if sys.argv[1:] == ["policy"] else "synth.dr.hold_target_percent=0.9",
    "synth.backsynth.clock_balance=true",
    "synth.backsynth.calls=80",
    "synth.backsynth.work=4000000",
    "synth.place.iterations=80",
]


def search(rtl, work, limit, *args, success=True):
    link = work / "clock_fallback/selected"
    prior = link.resolve()
    cmd = [compiler, "synth", "clock-fallback", rtl, "--top", source.stem, "--workdir", work, "--set", f"synth.clock.fallback.pass_limit={limit}"]
    if not any("fallback.hold_percent=" in item for item in args):
        cmd.extend(["--set", "synth.clock.fallback.hold_percent=0.5"])
    cmd.extend(item for setting in settings for item in ("--set", setting))
    proc = subprocess.run([*cmd, *args], cwd=root, capture_output=True, text=True, check=False)
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    result = json.loads(path.read_text())
    assert proc.returncode == int(not success), (
        work.name,
        proc.returncode,
        proc.stderr,
        result.get("error"),
        [{key: t.get(key) for key in ("mode", "setup_ps", "hold_ps", "reject")} for t in result.get("trials", [])],
    )
    assert result["reader"] == "slang"
    assert result["selected"] == ("keep" if success else None)
    assert link.resolve() == (path.parent / "keep" if success else prior)
    if success:
        assert not result["optional"] and not result["choice_proofs"]
        assert set(result["proof_graphs"]) == {"models", "ref_off"}
    for trial in result["trials"]:
        assert trial["proof"] == "proven-full" and len(trial["data"]) == 66 and len(trial["outputs"]) == 33
        assert trial["route_verify"] == {"complete": True, "open_nets": 0, "unrouted": 0, "violations": {}}
    return result


trade = ["--set", "synth.dr.hold_keep_wns=false"]
if sys.argv[1:] == ["policy"]:
    # A fresh workdir for each policy isolates the hold change from prior placement.
    cold = search(source, root / "repair", 1, *trade)
    (keep,) = cold["trials"]
    assert not keep["physical_hit"] and keep["setup_ps"] > 0 and keep["hold_ps"] >= 10
    assert len(keep["gate_members"]) == 1 and keep["pulse_checks"] == 133
    # Changing only the acceptance threshold must recheck the warm result.
    strict = search(source, root / "repair", 1, *trade, "--set", "synth.clock.fallback.hold_percent=1000", success=False)
    (failed,) = strict["trials"]
    assert failed["physical_hit"] and failed["reject"] == ["hold"]
    assert failed["sha256"]["route/routed.def"] == keep["sha256"]["route/routed.def"]
    original = search(source, root / "original", 1, success=False)
    (reference,) = original["trials"]
    assert reference["setup_ps"] > keep["setup_ps"] and reference["hold_ps"] < 0 and reference["reject"] == ["hold"]
    # An absolute include must not introduce an unsnapshotted proof dependency.
    include = root / "include.sv"
    include.write_text(f'`include "{source}"\n')
    rejected = search(include, root / "repair", 1, success=False)
    assert "without includes" in rejected["error"] and not rejected["trials"]
    raise SystemExit(0)

sv = root / "priority.sv"
sv.write_bytes(source.read_bytes())
result = search(sv, root / "compare", 3, *trade, "--set", "synth.clock.tree.skew_hold_margin_percent=0.35")
keep, short, ungated = result["trials"]
assert result["pass_budget"]["charged"] == 3 and [t["mode"] for t in result["trials"]] == ["keep", "short", "ungated"]
assert keep["pcrs_hold"]["checks"] == 100 and short["late"] == "late" and short["late_loads"]
assert not keep["reject"] and "setup" in short["reject"] and "setup" in ungated["reject"]
assert not ungated["gate_members"] and ungated["pulse_checks"] == 132
assert ungated["pcrs_hold"]["checks"] == 131 and len(next(iter(ungated["restored_checks"].values()))) == 32
old = keep["state_outputs"]["observed"].removesuffix(":Q")
new = ungated["state_outputs"]["observed"].removesuffix(":Q")
assert old != new and ungated["physical_aliases"] == {"observed": new}
assert ungated["state_replacements"] == {old: new} and new + ":D" in ungated["pcrs_hold"]["slack_ps"]

# Name similarity alone cannot identify the new state. Nor can two ports
# that disagree about the same register, or an inverted output.
match_state = runpy.run_path("lhd/clock_fallback.py")["match_state"]
before = {"clock_drivers": {"a": [], "b": []}, "state_outputs": {"x": "a:Q", "y": "a:Q"}}
for ports in ({}, {"x": "c:QN"}, {"x": "c:Q", "y": "d:Q"}, {"x": "c:Q", "y": "b:Q"}):
    try:
        match_state({"clock_drivers": {"c": [], "b": []}, "state_outputs": ports}, before)
    except ValueError:
        continue
    raise AssertionError(f"accepted ambiguous output match {ports}")
