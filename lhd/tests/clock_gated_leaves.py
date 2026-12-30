#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove actual PCRS leaf choices on the routed graph and check the DEF and clock report."""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import CLOCK_PLACEMENT, seq_library

root = Path(os.environ["TEST_TMPDIR"])
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
source = root / "fill_payload.prp"
template = Path("inou/prp/tests/equiv/fill_payload.prp").read_text()
source.write_text(template.replace("U32", "U4"))
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 2 [get_ports clk]\n"
    "set_input_delay -clock clk 0.3 [get_ports {advance d valid_in rst}]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)


def run(tag, work, *args):
    result = root / (tag + ".json")
    proc = subprocess.run(
        [compiler, *args, "--workdir", work, "--result-json", result], cwd=root, check=False, text=True, capture_output=True
    )
    assert proc.returncode == 0, (tag, proc.stdout[-1000:], proc.stderr[-1000:], result.read_text()[-1000:])
    return json.loads(result.read_text())


def prove(tag, ref, impl):
    result = run(
        "lec_" + tag,
        "proof_" + tag,
        "lec",
        "--ref",
        "lg:" + ref,
        "--impl",
        impl,
        "--top",
        "fill_payload.top",
        "--lib",
        "lg:cells",
        "--set",
        "formal.effort=proof",
    )
    proof = result["lec"]
    assert proof["verdict"] == "proven-full" and not proof["bounded"], proof


run("models", "gensim", "pass", "liberty", "gensim", lib, "--emit-dir", "lg:cells")
run("reference", "ref", "compile", source.name, "--top", "top", "--emit-dir", "lg:ref_lg")
work = root / "physical"
options = [
    "synth.mapper=bsyn",
    "synth.place.gp_seed=2",  # Keep the two proposed sites distinct.
    "synth.covers=false",
    *CLOCK_PLACEMENT,
    "synth.clock.report=true",
    "compile.clock.optional_gates=keep",
    "synth.clock.gate_min_bits=4",
    "synth.clock.gate=true",
    "synth.clock.tree=true",
    # The tree this test is about: the choices that are on by default now are tested in lhd_route_defaults_smoke.
    "synth.clock.tree.bypass_buffers=false",
    "synth.clock.tree.window_split=false",
    "synth.clock.tree.fast_trunk=false",
    "synth.clock.tree.cells=",
    "synth.clock.tree.balance=verified",
    f"synth.liberty={lib}",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    "synth.place=true",
    "synth.route=true",
    "synth.place.legalize=true",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
]
expected = {f"payload[{i}]:CLK" for i in range(4)}
for tag, budget in (("cold", 4), ("warm", 4), ("cached", 4), ("disabled", 0), ("restored", 4)):
    flags = [*options, f"synth.clock.tree.gated_leaves={budget}"]
    impl = "lg:" + tag + "_graph"
    data = run(
        tag,
        work,
        "synth",
        source.name,
        "--top",
        "top",
        *[item for flag in flags for item in ("--set", flag)],
        "--stats",
        "--emit-dir",
        impl,
    )
    place = data["qor"]["place"]
    route = place["route"]
    assert route["complete"] and not (route["unrouted"] or route["findings"])
    if tag in ("warm", "cached", "disabled"):
        assert place["incremental"]["hit"] == (tag != "disabled"), place["incremental"]
    tree = json.loads((work / "synth/place/pcrs_clock.json").read_text())
    design = (work / "synth/route/routed.def").read_text()
    if tag == "cold":
        cold_def = design
    elif tag in ("warm", "cached"):
        assert design == cold_def
    direct = [pin for net in tree["networks"] for pin in net.get("gate_leaf_sinks", [])]
    lines = [line.split("+")[0] for line in design.splitlines() if " GCLK )" in line]
    assert len(lines) == 1
    sinks = re.findall(r"\( (\S+) CLK \)", lines[0])
    if budget:
        (trial,) = tree["gate_leaf_trials"]
        assert trial["operation"] == "planned_gate_leaf" and trial["decision"] == "accepted", trial
        assert trial["saved_area_um2"] > 0 and trial["saved_activity_weighted_cap_ff"] > 0
        assert len(direct) == len(sinks) == 4 and set(direct) == expected == {cell + ":CLK" for cell in sinks}
    else:
        assert not tree["gate_leaf_trials"] and not direct and not sinks
    prove(tag, "ref_lg", impl)

# Compare two legal sites for a real copy. A tighter displacement limit
# must invalidate the selected layout and restore the original fanout tree.
source.write_text(template.replace("U32", "U16"))
run("wide", "wide_ref", "compile", source.name, "--top", "top", "--emit-dir", "lg:wide_lg")
work = root / "split"
for tag, fraction in (("split", "0.20"), ("warm_split", "0.20"), ("repeat_split", "0.20"), ("tight", "0.05")):
    flags = [*options, "synth.clock.tree.gated_leaves=1", f"synth.clock.tree.skew_period_fraction={fraction}"]
    impl = "lg:" + tag + "_graph"
    data = run(
        tag,
        work,
        "synth",
        source.name,
        "--top",
        "top",
        *[item for flag in flags for item in ("--set", flag)],
        "--stats",
        "--emit-dir",
        impl,
    )
    place = data["qor"]["place"]
    assert place["route"]["complete"] and not (place["route"]["unrouted"] or place["route"]["findings"])
    tree = json.loads((work / "synth/place/pcrs_clock.json").read_text())
    design = (work / "synth/route/routed.def").read_text()
    if tag == "split":
        split_def = design
    else:
        assert place["incremental"]["hit"] == (tag != "tight"), place["incremental"]
        assert (design == split_def) == (tag != "tight")
    trials = tree["gate_partition_trials"]
    assert {t["location"] for t in trials} == {"near_sinks", "toward_enable"}
    lines = [line.split("+")[0] for line in design.splitlines() if " GCLK )" in line]
    if tag == "tight":
        assert all(t["decision"] == "clock_offset" and t["limiting_pin"] for t in trials), trials
        assert len(lines) == 1 and "__pcrs_leaf_" not in design
    else:
        (winner,) = [t for t in trials if t["decision"] == "accepted"]
        assert winner["control_load_ff"] > 0 and winner["direct_residual"]
        by_gate = {n["source_instance"]: n for n in tree["networks"] if "gate_leaf_sinks" in n}
        assert set(by_gate) == {winner["gate"], winner["copy"]}
        assert len(lines) == 2
        direct = []
        for gate, network in by_gate.items():
            (line,) = [line for line in lines if f"( {gate} GCLK )" in line]
            sinks = [cell + ":CLK" for cell in re.findall(r"\( (\S+) CLK \)", line)]
            assert not network["branches"] and len(sinks) == 8
            assert set(sinks) == set(network["gate_leaf_sinks"]) == set(network["estimated_direct_sink_arrivals_ps"])
            direct.extend(sinks)
        assert set(direct) == {f"payload[{i}]:CLK" for i in range(16)}
    prove(tag, "wide_lg", impl)
