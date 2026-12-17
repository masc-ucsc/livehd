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
from sky130_fixture import CLOCK_PLACEMENT, seq_library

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
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    *CLOCK_PLACEMENT,
    "synth.clock.gate_min_bits=4",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.clock.tree.after_gr=false",
]


def search(delay, limit, expected, warm=False, reserve=10, preview=False, stagger=False):
    # With both banks in one synthesis region, separate the data arrivals
    # by 1 ps in the local recovery case to break the setup tie.
    data = ("set_input_delay -clock clk 2.649 [get_ports d0]\n"
            "set_input_delay -clock clk 2.65 [get_ports d1]\n" if stagger else
            "set_input_delay -clock clk 2.65 [get_ports {d0 d1}]\n")
    sdc.write_text(
        "create_clock -name clk -period 3 [get_ports clk]\n"
        f"set_input_delay -clock clk {delay} [get_ports {{advance rst permit0 permit1}}]\n"
        f"{data}"
        "set_output_delay -clock clk 0.1 [all_outputs]\n"
    )
    work = root / str(delay)
    link = work / "clock_fallback/selected"
    prior = link.resolve()
    cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--workdir", work, "--set", f"synth.clock.fallback.pass_limit={limit}"]
    cmd.extend(["--set", f"synth.place.iterations={90 if preview else 78}"])
    # On the joined synthesis region the routed case needs a different
    # placement from the preview to expose a hold failure on bank 0.
    cmd.extend(["--set", f"synth.clock.tree.leaf_pull={1 if preview else 1.1}",
                "--set", f"synth.place.grid.density={8 if preview else 12}"])
    if preview:
        cmd.extend(["--set", "synth.clock.fallback.plan_first=true"])
    else:
        # Repair to a small positive target, then apply the independent
        # 10 or 40 ps reserve when choosing between the routed alternatives.
        cmd.extend(["--set", "synth.dr.hold_target_ps=2"])
    if reserve != 10:
        cmd.extend(["--set", f"synth.clock.fallback.hold_ps={reserve}"])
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
    assert budget["charged"] == limit == len(trials) + len(report.get("previews", []))
    if preview:
        reference, bypass = report["previews"]
        assert reference["mode"] == "keep" and not reference["risks"] and reference["hold_ps"] > reserve
        assert reference["control"] is None and bypass["mode"] == "bypass" and "hold" in bypass["risks"]
        assert report["route_order"] == ["keep", "routed_local", "bypass"]
        assert list(trials) == ["keep", "routed_local"]
        assert budget["skipped"] == [{"mode": "ungated", "preview": True, "passes": 1}]
    else:
        modes = ["keep", "local", "bypass", "ungated"]
        assert list(trials) == modes[:limit] and [s["mode"] for s in budget["skipped"]] == modes[limit:]
    for trial in trials.values():
        assert trial["physical_hit"] == warm and trial["route_verify"]["complete"] and trial["proof"] == "proven-full"
    keep = trials["keep"]
    assert keep["reject"] == ["hold"] and keep["setup_ps"] > 0
    if preview:
        assert 0 < keep["hold_ps"] < reserve
    else:
        assert keep["hold_ps"] < 0
    assert keep["worst_path"][-1].startswith("payload1[")
    recovery = keep["recovery"]
    assert recovery["check"] == "hold" and recovery["pin"] == keep["limiting_hold"][1]
    assert recovery["pin"].startswith("payload0[") and recovery["pin"].endswith(":D")
    assert keep["control_origin"][recovery["gate"]] == keep["control"]
    local = "routed_local" if preview else "local"
    if local in trials:
        bank = sorted(f"payload0[{bit}]" for bit in range(12))
        assert keep["gate_members"][recovery["gate"]] == trials[local]["bypass_bits"] == bank
        assert len(trials[local]["controls"]) == 2
    return trials


if sys.argv[1:] == ["preview"]:
    # There is budget for only one alternative after the two forecasts
    # and the routed reference. Neither forecast identified bank 0 alone.
    cold = search(0.367, 4, "routed_local", preview=True)
    assert cold["routed_local"]["hold_ps"] >= 10
    warm = search(0.367, 4, "routed_local", preview=True, warm=True)
    for mode in cold:
        assert cold[mode]["sha256"]["route/routed.def"] == warm[mode]["sha256"]["route/routed.def"]
    raise SystemExit(0)

cold = search(0.393, 3, "local", stagger=True)
assert cold["local"]["hold_ps"] >= 10 and cold["bypass"]["reject"] == ["hold"]
warm = search(0.393, 2, "local", warm=True, stagger=True)
for mode, trial in warm.items():
    assert trial["sha256"]["route/routed.def"] == cold[mode]["sha256"]["route/routed.def"]
search(0.393, 1, None, warm=True, stagger=True)
# At the earlier arrival the shared bypass gets routed hold repair.
# Local hold is positive but only the shared bypass clears the reserve.
tight = search(0.390, 3, "bypass", reserve=40)
assert 0 < tight["local"]["hold_ps"] < 40 <= tight["bypass"]["hold_ps"]

# A PCRS copy and its data pins must lead to the original BSYN donor.
for check, pin in (("setup", "a:D"), ("hold", "copy:GATE"), ("endpoint_hold_margin", "a:D")):
    probe = {
        "mode": "keep",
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
    probe.update(controls=["donor:GATE", "other:GATE"], reject=probe.pop("risks"))
    assert driver["routed_bypass"](probe, [{"bypass_bits": ["b"]}]) == ["a"]
    assert driver["routed_bypass"](probe, [{"bypass_bits": ["a"]}]) is None
    assert driver["routed_bypass"]({**probe, "mode": "buffered"}, []) is None
    probe["reject"].append("rc_loop_nets")
    assert driver["routed_bypass"](probe, []) is None


# A passing setup path into a gate cannot identify a hold failure on an output.
unrelated = {
    "mode": "keep",
    "controls": ["donor:GATE", "other:GATE"],
    "worst_path": ["enable", "donor:GATE"],
    "gate_members": {"donor:GATE": ["a"], "other:GATE": ["b"]},
    "reject": ["hold"],
    "limiting_hold": [-2, "out"],
    "data": ["a:D", "b:D"],
}
assert driver["routed_bypass"](unrelated, []) is None
