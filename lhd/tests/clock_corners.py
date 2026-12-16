#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Resolve a split setup library and a faster hold corner throughout clock fallback."""

import copy
import json
import os
import re
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import lib_cell, seq_library

root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
source = root / "bank.prp"
source.write_text("""pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg payload:U8:[clock_pin=clk, reset_pin=rst] = 0
  if advance { payload = if valid_in { d } else { 0b? } }
  q = payload
}
""")
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 2 [get_ports clk]\n"
    "set_input_delay -clock clk 0.3 [get_ports {advance d rst}]\n"
    "set_input_delay -clock clk 1.95 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)

# Synthetic speed variation on cell delays only. The setup model needs
# both views to deliver the clock gate and the logic driving it.
text = lib.read_text()
icg = lib_cell(text, "sky130_fd_sc_hd__dlclkp_1")
logic, gate, fast = (root / name for name in ("logic.lib", "gate.lib", "fast.lib"))
logic.write_text(text.replace(icg, ""))
gate.write_text(text[: text.index('cell ("')] + icg + "}\n")
settings = [
    f"synth.liberty={fast},{logic},{gate}",
    f"synth.sdc={sdc}",
    f"synth.lef={tech},{lef}",
    "synth.covers=false",
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.route.hold_max_area_frac=0.8",
]


def run(scale, warm, damage=None):
    def delays(match):
        return match[1] + re.sub(
            r"[-+]?\d+\.\d+(?:[eE][-+]?\d+)?",
            lambda n: f"{float(n[0]) * scale:.10f}",
            match[2],
        )

    other = text.replace("tt_025C_1v80", "scaled_1v95").replace(
        "voltage : 1.8000000000", "voltage : 1.9500000000"
    )
    fast.write_text(
        re.sub(
            r"(cell_(?:rise|fall)\s*\([^{}]*?\)\s*\{[^{}]*?values\s*\()([^)]*)",
            delays,
            other,
        )
    )
    link = root / "clock_fallback/selected"
    if damage:
        previous = link.resolve(strict=True)
        # A missing fast arc can otherwise inherit a finite value from
        # the nominal view and pass every slack check.
        model = fast.read_text()
        cell = lib_cell(model, "sky130_fd_sc_hd__dlclkp_1")
        before, after = {
            "hold": ("hold_rising", "hold_falling"),
            "delay": ('"combinational"', '"combinational_rise"'),
        }[damage]
        fast.write_text(model.replace(cell, cell.replace(before, after)))
    cmd = [
        compiler,
        "synth",
        "clock-fallback",
        source,
        "--top",
        "top",
        "--workdir",
        root,
        "--plan-first",
        *[arg for value in settings for arg in ("--set", value)],
    ]
    proc = subprocess.run(cmd, cwd=root, text=True, capture_output=True, check=False)
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    if damage:
        assert proc.returncode == 1 and report["selected"] is None and link.resolve(strict=True) == previous
        assert not report["trials"] and f"missing {damage} arc" in report["error"]
        qor = json.loads((path.parent / "preview_keep/synth.json").read_text())["qor"]
        (arc,) = qor["clock_audit"]["borrowed_arcs"]
        assert arc["kind"] == damage and arc["from"].endswith(":CLK")
        assert arc["to"].endswith(":GATE" if damage == "hold" else ":GCLK")
        assert Path(arc["corner"]).name == fast.name and arc["to"] in report["error"]
        stats = qor["bsyn"]
        assert stats["budget_reason"] == "incomplete_clock_checks" and not stats["trials"] and not stats["commits"]
        if damage == "hold":
            (control,) = stats["clock_controls"]
            assert control["seed"]["hold"] == "borrowed_arc" and not control["seed"]["checks_complete"]
        return
    assert proc.returncode == 0 and report["selected"] == "bypass", (
        proc.stderr,
        report,
    )
    setup, hold = report["timing_corners"]
    assert setup == report["model_corner"] and setup.startswith("sha256:")
    assert Path(hold).name == fast.name
    for item in report["previews"] + report["trials"]:
        assert item["timing_corners"] == [setup, hold], item
        assert item["reject"] in ([], ["setup"]), item
    trials = {t["mode"]: t for t in report["trials"]}
    assert trials["keep"]["reject"] == ["setup"] and not trials["bypass"]["reject"]
    for item in trials.values():
        assert item["physical_hit"] == warm and item["proof"] == "proven-full"
    audit = json.loads((path.parent / "bypass/route/clock_audit.json").read_text())
    assert not audit["borrowed_arcs"]
    return trials["bypass"], audit


cold, audit = run(0.95, False)
warm, _ = run(0.95, True)
changed, _ = run(0.90, False)
assert all(
    cold[key] == warm[key]
    for key in ("setup_ps", "hold_ps", "gate_members", "timing_corners")
)
assert cold["sha256"]["route/routed.def"] == warm["sha256"]["route/routed.def"]
assert cold["timing_corners"][0] == changed["timing_corners"][0]
assert (
    cold["timing_corners"][1] != changed["timing_corners"][1]
    and cold["hold_ps"] != changed["hold_ps"]
)

driver = runpy.run_path("lhd/clock_fallback.py")
for corner, check in (
    (0, "setup_rise_ps"),
    (1, "setup_fall_ps"),
    (1, "hold_rise_ps"),
    (1, "hold_fall_ps"),
):
    stale = copy.deepcopy(audit)
    control = next(p for p in stale["pins"] if p["gate"] and not p["clock_pin"])
    del control["corners"][corner][check]
    try:
        driver["audit_checks"](stale, {})
    except ValueError as error:
        assert "missing or nonfinite timing" in str(error), error
    else:
        raise AssertionError((corner, check))


# An intact timing table for the wrong library must not qualify an edit.
stale = copy.deepcopy(audit)
control = next(p for p in stale["pins"] if p["gate"] and not p["clock_pin"])
control["corners"].reverse()
try:
    driver["audit_checks"](stale, {})
except ValueError as error:
    assert "incomplete corners" in str(error), error
else:
    raise AssertionError("accepted mismatched corner order")

for key, value, message in (
    ("source_edge", "fall", "wrong source edge"),
    ("width_ps", 1, "invalid pulse"),
    ("early_slew_ps", -1, "invalid clock slew"),
    ("slack_ps", 1, "inconsistent pulse slack"),
):
    stale = copy.deepcopy(audit)
    flop = next(p for p in stale["pins"] if p["clock_pin"] and not p["gate"])
    flop["corners"][1]["high"][key] = value
    try:
        driver["audit_checks"](stale, {})
    except ValueError as error:
        assert message in str(error), error
    else:
        raise AssertionError(key)

selected = root / "clock_fallback/selected"
timing = json.loads((selected / "timing.json").read_text())["designs"][0]
selected_audit = json.loads((selected / "route/clock_audit.json").read_text())
for field, value in (("arrival", 99), ("slew", 99), ("source_edge", "fall")):
    stale = copy.deepcopy(timing)
    stale["propagated_clock_sinks"][-1]["early"]["rise"][field] = value
    try:
        driver["check_propagation"](stale, selected_audit)
    except ValueError as error:
        assert "changed" in str(error), error
    else:
        raise AssertionError(field)

run(0.95, False, damage="hold")
run(0.95, False, damage="delay")
