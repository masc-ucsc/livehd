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
  q0 = payload0
  if !advance { payload0 = if permit0 { d0 } else { 0b? } }
  reg payload1:U12:[clock_pin=clk, reset_pin=rst] = 0
  q1 = payload1
  if !advance { payload1 = if permit1 { d1 } else { 0b? } }
}
""")
sdc = root / "signals.sdc"
settings = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    "synth.backsynth.virtual_buffers=true",  # the layouts do not follow how the mapper builds trees
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    # The hold windows below are a few ps wide: keep the mapped structure they were measured on.
    "pass.bsyn.topology=xag",
    *CLOCK_PLACEMENT,
    "synth.clock.gate_min_bits=4",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.clock.tree.after_gr=false",
]


def launch(work, early, limit, reserve, preview=False, data=False):
    """Route the bank with one early arrival: the controls or, with data, the first edge of d0."""
    # Bank 1 always limits setup. Its data arrives last, and so little later than
    # d0 that a delay cell on one pin of bank 0 would cost the clock its slack.
    control, d0 = (0.6, f"set_input_delay -min -clock clk {early} [get_ports d0]\nset_input_delay -max -clock clk 2.64 [get_ports d0]") \
        if data else (early, "set_input_delay -clock clk 2.649 [get_ports d0]")
    sdc.write_text(
        "create_clock -name clk -period 3 [get_ports clk]\n"
        f"set_input_delay -clock clk {control} [get_ports {{advance rst permit0 permit1}}]\n"
        f"{d0}\n"
        "set_input_delay -clock clk 2.65 [get_ports d1]\n"
        "set_output_delay -clock clk 0.1 [all_outputs]\n"
    )
    cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--workdir", work, "--set", f"synth.clock.fallback.pass_limit={limit}"]
    # Keep the same grid across every arm of a comparison.
    cmd.extend(["--set", "synth.place.iterations=96", "--set", "synth.place.grid.density=9", "--set", "synth.clock.tree.leaf_pull=1"])
    # Repair to a small positive target, then apply the independent
    # reserve when choosing between the routed alternatives.
    cmd.extend(["--set", "synth.dr.hold_target_ps=2", "--set", f"synth.clock.fallback.hold_ps={reserve}"])
    if preview:
        cmd.extend(["--set", "synth.clock.fallback.plan_first=true"])
    return subprocess.run(
        cmd + [arg for flag in settings for arg in ("--set", flag)], cwd=root, text=True, capture_output=True, check=False
    )


def early_arrival(hold, data=False):
    """The arrival at which the routed reference ends with this hold slack (ps)."""
    # The slack follows the arrival one to one on a fixed route. Measure it
    # once without a violation, so that the few ps between two arms do not
    # depend on where the placer of this machine put the bank.
    relaxed = 0.6 if data else 0.45
    proc = launch(root / f"relaxed_{data}", relaxed, 1, 0, data=data)
    assert proc.returncode == 0, proc.stderr
    (keep,) = json.loads(Path(proc.stdout.strip()).read_text())["trials"]
    assert keep["mode"] == "keep" and keep["hold_ps"] > hold and keep["limiting_hold"][1].startswith("payload0[")
    return round(relaxed - (keep["hold_ps"] - hold) / 1000, 4)


def search(early, limit, expected, warm=False, reserve=10, preview=False, data=False):
    work = root / str(early)
    link = work / "clock_fallback/selected"
    prior = link.resolve()
    proc = launch(work, early, limit, reserve, preview, data)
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
    # Below its target of 2 ps the router repairs hold where it finds setup room. A
    # reference that only misses the reserve needs no repair.
    assert keep["hold_ps"] < 0 if data else 0 < keep["hold_ps"] < reserve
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
    early = early_arrival(5)
    cold = search(early, 4, "routed_local", preview=True)
    assert cold["routed_local"]["hold_ps"] >= 10
    warm = search(early, 4, "routed_local", preview=True, warm=True)
    for mode in cold:
        assert cold[mode]["sha256"]["route/routed.def"] == warm[mode]["sha256"]["route/routed.def"]
    raise SystemExit(0)

# Bank 0 also sees an early data edge, so it fails hold whichever bank PCRS delays.
early = early_arrival(-4, data=True)
cold = search(early, 3, "local", reserve=5, data=True)
assert cold["local"]["hold_ps"] >= 5 and cold["bypass"]["reject"] == ["hold"]
warm = search(early, 2, "local", warm=True, reserve=5, data=True)
for mode, trial in warm.items():
    assert trial["sha256"]["route/routed.def"] == cold[mode]["sha256"]["route/routed.def"]
search(early, 1, None, warm=True, reserve=5, data=True)
# Leave both the reference and local above the 2 ps repair target and below the
# reserve. Otherwise a last-resort repair can lift local over the reserve too.
# Local ends up to 18 ps above the reference.
tight = search(early_arrival(12), 3, "bypass", reserve=40)
assert 2 <= tight["keep"]["hold_ps"] < 40
assert 2 <= tight["local"]["hold_ps"] < 40 <= tight["bypass"]["hold_ps"] and tight["local"]["reject"] == ["hold"]
# A few ps earlier one endpoint of the reference is below the 2 ps target. It has no setup room at its own pin and shares its
# start net with no other failing endpoint (synth.dr.hold_min_share=2): the last resort repairs it there.
early = early_arrival(0)
proc = launch(root / "alone", early, 1, 0)
assert proc.returncode == 0, proc.stderr
(keep,) = json.loads(Path(proc.stdout.strip()).read_text())["trials"]
repair = json.loads((root / "alone/clock_fallback/work/keep/synth/synth/route/post_hold.json").read_text())
first, last = repair["rounds"][:2]
assert first["failing"] == 1 and first["hold_wns_ps"] < 2 and first["stop"] == "no fix with setup room", repair
assert last["last_resort"] and last["kept"] and last["fixes"] == 1, repair
assert keep["hold_ps"] >= 2 and keep["setup_ps"] > 0 and not keep["reject"], keep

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
