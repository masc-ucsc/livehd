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


def run(scale, warm):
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
