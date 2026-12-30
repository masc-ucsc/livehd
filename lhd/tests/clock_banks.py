#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Selectively bypass one bank and follow independent control paths through routing."""

import json
import os
import runpy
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
sdc = root / "signals.sdc"
driver = runpy.run_path("lhd/clock_fallback.py")


def read(path):
    return json.loads(path.read_text())


def search(bits, optional, late=1, fraction=0.20):
    run = "" if optional else ", run:Bool"
    text = f"""pub mod top(advance:Bool{run}, clk:Clock, d0:U{bits}, d1:U{bits}, rst:Reset, permit0:Bool, permit1:Bool) -> (q0:U{bits}@[], q1:U{bits}@[]) {{
"""
    for i in (0, 1):
        text += f"  reg payload{i}:U{bits}:[clock_pin=clk, reset_pin=rst] = 0\n"
        text += f"  q{i} = payload{i}\n"  # the flop: read before the write
        if optional:
            text += f"  if advance {{ payload{i} = if permit{i} {{ d{i} }} else {{ 0b? }} }}\n"
        else:
            enable = "run" if i else "advance"
            text += f"  if {enable} and permit{i} {{ payload{i} = d{i} }}\n"
    source.write_text(text + "}\n")
    early = "advance" if optional else "advance run"
    sdc.write_text(
        "create_clock -name clk -period 3 [get_ports clk]\n"
        f"set_input_delay -clock clk 0.55 [get_ports {{{early} d0 d1 rst permit{1 - late}}}]\n"
        f"set_input_delay -clock clk 2.45 [get_ports permit{late}]\n"
        "set_output_delay -clock clk 0.1 [all_outputs]\n"
    )
    settings = [
        f"synth.liberty={lib}",
        "synth.rcx_rules=",
        "synth.backsynth.virtual_buffers=true",  # the layouts do not follow how the mapper builds trees,
        "synth.fanout.deadline=false",  # nor which loads of a tree stay on its driver
        f"synth.lef={tech},{lef}",
        f"synth.sdc={sdc}",
        "synth.covers=false",
        "pass.bsyn.topology=mixed",  # Preserve the bank layout used to set the hold reserve.
        *CLOCK_PLACEMENT,
        "synth.backsynth.calls=10",  # a short search: the winners below depend on single cells
        "synth.clock.gate_min_bits=4",
        "synth.clock.tree.leaf_pull=1",
        "synth.place.iterations=90",
        "synth.place.grid.density=9",
        "synth.place.pcrs.reset_pipeline=false",
        "synth.dr.hold_max_area_frac=0.80",
        f"synth.clock.tree.skew_period_fraction={fraction}",
        "synth.clock.tree.after_gr=true",
    ]
    proc = subprocess.run(
        [
            compiler,
            "synth",
            "clock-fallback",
            source,
            "--top",
            "top",
            "--workdir",
            root,
            "--set", "synth.clock.fallback.far_leaf=true",
            # The faster parent trial must also clear the hold reserve.
            *([] if optional else ["--set", "synth.clock.fallback.hold_percent=0.5"]),
            *[item for setting in settings for item in ("--set", setting)],
        ],
        cwd=root,
        capture_output=True,
        text=True,
        check=False,
    )
    path = Path(proc.stdout.strip())
    result = read(path)
    assert proc.returncode == 0, (proc.stderr, result)
    assert (root / "clock_fallback/selected").resolve() == path.parent / result["selected"]
    trials = {t["mode"]: t for t in result["trials"]}
    for t in trials.values():
        assert t["proof"] == "proven-full" and "sha256" in t, t
        assert set(t["replacement_controls"]) == set(trials["keep"]["gate_members"])
    keep = trials["keep"]
    assert keep["worst_path"][0] == f"permit{late}" and keep["worst_path"][-1] == keep["control"]
    assert len(keep["controls"]) == 2
    assert keep["gate_members"][keep["control"]] == sorted(f"payload{late}[{b}]" for b in range(bits))
    return path.parent, result["selected"], trials


if sys.argv[1:] == ["alternatives"]:
    # The ungated route used to report a duplicate via-pad resistor as a
    # loop. With the looser bound the same placement now qualifies on timing.
    loose, winner, choices = search(12, True)
    assert winner == "ungated" and choices["ungated"]["loop_nets"] == 0
    assert choices["ungated"]["setup_ps"] > choices["local"]["setup_ps"]

    # Only bank 1 needs D checks for its restored term, including after a split.
    folder, selected, trials = search(10, False)
    assert selected == "short" and list(trials) == ["keep", "short", "parent", "ungated"]
    control = trials["keep"]["control"]
    late_bits = trials["keep"]["gate_members"][control]
    assert trials["short"]["restored_checks"] == {control: [bit + ":D" for bit in late_bits]}
    parent = trials["parent"]
    # Placement decides on which side of the 15 ps margin the parent ends. Either way the margin has to decide it.
    assert ("hold" in parent["reject"]) == (parent["hold_ps"] < 15) and trials["short"]["hold_ps"] >= 15
    assert set(parent["parent_bits"]) < set(late_bits)
    assert parent["restored_checks"] == {control: [bit + ":D" for bit in parent["parent_bits"]]}
    assert len(trials["ungated"]["restored_checks"]) == 2
    raise SystemExit(0)

cold = {}
for repeat in range(3):
    folder, selected, trials = search(12, True, fraction=0.05)
    assert selected == "local" and list(trials) == ["keep", "local", "bypass", "ungated"]
    assert read(folder / "choices.json")["lec"]["verdict"] == "proven-full"
    local = trials["local"]
    assert local["bypass_bits"] == trials["keep"]["gate_members"][trials["keep"]["control"]]
    assert len(local["controls"]) == 2 and len(trials["bypass"]["controls"]) == 1
    assert local["setup_ps"] > trials["keep"]["setup_ps"] and trials["ungated"]["reject"] == ["arrival"]
    assert "synth.clock.bypass_regs=payload1" in read(folder / "local/synth.argv.json")
    for mode, trial in trials.items():
        assert trial["physical_hit"] == bool(repeat)
        if repeat:
            for key in ("gate_members", "control_origin", "mapped_state", "replacement_controls", "setup_ps", "hold_ps", "reject"):
                assert cold[mode][key] == trial[key]
            assert cold[mode]["sha256"]["route/routed.def"] == trial["sha256"]["route/routed.def"]
    if not repeat:
        cold = trials

# Neither balanced counts nor good timing can certify crossed gates.
bad = root / "bad"
bad.mkdir()
for name in ("route", "timing.json", "pcrs_clock.json"):
    (bad / name).symlink_to(folder / "keep" / name)
structure = read(folder / "keep/pcrs_clock_structure.json")
a, b = [next(iter(f["flop_pins_by_gate"].values())) for f in structure["gating_functions"]]
a[0], b[0] = b[0], a[0]
(bad / "pcrs_clock_structure.json").write_text(json.dumps(structure))
qor = read(folder / "keep/synth.json")["qor"]
try:
    driver["audit_bank"](bad, qor, {}, True)
except ValueError as error:
    assert "wrong clock branch" in str(error), error
else:
    raise AssertionError("accepted swapped clock sinks")

# Keep every sink name and physical connection intact but attach a
# different producer occurrence to one clock crossing.
structure = read(folder / "keep/pcrs_clock_structure.json")
crossings = [
    item
    for row in structure["mapped_state"]
    if row["kind"] == "flop"
    for item in row["inputs"]
    if item["pin"].endswith(":CLK") and item.get("region_outputs")
]
assert crossings
crossings[0]["region_outputs"][-1]["occurrence"] += "other."
(bad / "pcrs_clock_structure.json").write_text(json.dumps(structure))
try:
    driver["audit_bank"](bad, qor, {}, True)
except ValueError as error:
    assert "wrong mapped region" in str(error), error
else:
    raise AssertionError("accepted a clock from a different mapped region occurrence")
for entry in qor["bsyn"]["clock_controls"]:
    if entry["pin"] != trials["keep"]["control"]:
        entry["selected"]["checks_complete"] = False
try:
    driver["audit_bank"](folder / "keep", qor, {}, True)
except ValueError as error:
    assert "incomplete BSYN" in str(error), error
else:
    raise AssertionError("ignored missing checks on the faster enable")

# Independently inspect the remaining routed inputs. The other optional
# predicate still gates its bank, and advance remains required on both.
local_dir = folder / "local"
audit = read(local_dir / "route/clock_audit.json")
(design,) = read(local_dir / "timing.json")["designs"]
nets = driver["routed_nets"](local_dir, {b: b + ":CLK" for b in local["clock_drivers"]}, local["clock_drivers"], audit)


def loads(name):
    return (
        driver["control_loads"](nets, design, local["clock_drivers"], local["gate_members"], name) if "PIN:" + name in nets else []
    )


assert loads("permit1") == []
assert loads("advance") == local["controls"]
(control,) = loads("permit0")
assert all(b.startswith("payload0[") for b in local["gate_members"][control])

# The local trial must follow the changed constraint even in a reused workdir.
folder, _, trials = search(12, True, late=0, fraction=0.05)
local = trials["local"]
assert not local["physical_hit"] and "synth.clock.bypass_regs=payload0" in read(folder / "local/synth.argv.json")
assert local["sha256"]["route/routed.def"] != cold["local"]["sha256"]["route/routed.def"]
