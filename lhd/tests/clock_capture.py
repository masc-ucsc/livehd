#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Choose the gated bank that failed capture even when a different bank limits setup."""

import json
import os
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import seq_library

root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
driver = runpy.run_path("lhd/clock_fallback.py")
source = root / "fill_payload.prp"
source.write_text("""pub mod top(advance:Bool, clk:Clock, d0:U12, d1:U12, rst:Reset, permit0:Bool, permit1:Bool) -> (q0:U12@[], q1:U12@[]) {
  reg payload0:U12:[clock_pin=clk, reset_pin=rst] = 0
  if !advance { payload0 = if permit0 { d0 } else { 0b? } }
  q0 = payload0
  reg payload1:U12:[clock_pin=clk, reset_pin=rst] = 0
  if !advance { payload1 = if permit1 { d1 } else { 0b? } }
  q1 = payload1
}
""")
sdc = root / "signals.sdc"
settings = [
    f"synth.liberty={lib}",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.route.hold_max_area_frac=0.80",
    "synth.clock.tree.after_gr=false",
]


def search(delay, limit, expected, warm=False, reserve=10):
    sdc.write_text(
        "create_clock -name clk -period 3 [get_ports clk]\n"
        f"set_input_delay -clock clk {delay} [get_ports {{advance rst permit0 permit1}}]\n"
        "set_input_delay -clock clk 2.65 [get_ports {d0 d1}]\n"
        "set_output_delay -clock clk 0.1 [all_outputs]\n"
    )
    work = root / str(delay)
    link = work / "clock_fallback/selected"
    prior = link.resolve()
    cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--workdir", work, "--pass-limit", str(limit)]
    if reserve != 10:
        cmd.extend(["--hold-ps", str(reserve)])
    proc = subprocess.run(
        cmd + [arg for flag in settings for arg in ("--set", flag)], cwd=root, text=True, capture_output=True, check=False
    )
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    assert proc.returncode == int(expected is None) and report["selected"] == expected, (proc.stderr, report.get("error"))
    assert link.resolve(strict=True) == (path.parent / expected if expected else prior)
    trials = {t["mode"]: t for t in report["trials"]}
    budget = report["pass_budget"]
    assert budget["charged"] == limit == len(trials)
    modes = ["keep", "local", "bypass", "ungated"]
    assert list(trials) == modes[:limit] and [s["mode"] for s in budget["skipped"]] == modes[limit:]
    for trial in trials.values():
        assert trial["physical_hit"] == warm and trial["route_verify"]["complete"] and trial["proof"] == "proven-full"
    keep = trials["keep"]
    assert keep["reject"] == ["hold"] and keep["hold_ps"] < 0 < keep["setup_ps"]
    assert keep["worst_path"][-1].startswith("payload1[")
    recovery = keep["recovery"]
    assert recovery["check"] == "hold" and recovery["pin"] == keep["limiting_hold"][1]
    assert recovery["pin"].startswith("payload0[") and recovery["pin"].endswith(":D")
    assert keep["control_origin"][recovery["gate"]] == keep["control"]
    if "local" in trials:
        bank = sorted(f"payload0[{bit}]" for bit in range(12))
        assert keep["gate_members"][recovery["gate"]] == trials["local"]["bypass_bits"] == bank
        assert len(trials["local"]["controls"]) == 2
    return trials


cold = search(0.41, 3, "local")
assert cold["local"]["hold_ps"] >= 10 and cold["bypass"]["reject"] == ["hold"]
warm = search(0.41, 2, "local", warm=True)
for mode, trial in warm.items():
    assert trial["sha256"]["route/routed.def"] == cold[mode]["sha256"]["route/routed.def"]
search(0.41, 1, None, warm=True)
# Local hold is positive in both builds, at 9 or 37 ps. The shared
# bypass has over 90 ps. Only the latter satisfies the tighter reserve.
tight = search(0.38, 3, "bypass", reserve=40)
assert 0 < tight["local"]["hold_ps"] < 40 <= tight["bypass"]["hold_ps"]

# A PCRS copy and its data pins must lead to the original BSYN donor.
for check, pin in (("setup", "a:D"), ("hold", "copy:GATE"), ("endpoint_hold_margin", "a:D")):
    probe = {
        "worst_path": ["d", "b:D"],
        "gate_members": {"copy:GATE": ["a"], "other:GATE": ["b"]},
        "control_origin": {"copy:GATE": "donor:GATE", "other:GATE": "other:GATE"},
        "data": ["a:D", "b:D"],
        "reject": [],
        "risks": [check],
        "limiting_" + check: [-2, pin],
        "pcrs_hold": {"worst": {"pin": pin}},
    }
    assert driver["target_control"](probe) and probe["control"] == "donor:GATE"
    assert probe["recovery"] == {"check": check, "pin": pin, "gate": "copy:GATE"}
