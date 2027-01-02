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
if sys.argv[1:]:
    # These cases move the data and expect the slack to move by as much. With a margin the choice between the clock trees
    # would depend on the slack.
    settings.append("synth.clock.tree.skew_hold_margin_percent=0")
if sys.argv[1:] == ["preview"]:
    # The hold forecasts of the reference and of the bypass must lie on both sides of the reserve. They do in this layout.
    settings.append("synth.place.cell_repulsion.start=0.3")


def launch(work, early, limit, hold_percent, steps, preview=False, data=False):
    """Route the bank with one early arrival: the controls or, with data, the first edge of d0."""
    # The data of bank 1 arrives last, and so little later than d0 that a delay
    # cell on one pin of the other bank would cost the clock its slack.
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
    cmd.extend(["--set", f"synth.place.iterations={steps}", "--set", "synth.place.grid.density=9", "--set", "synth.clock.tree.leaf_pull=1"])
    # Repair to a small positive target, then apply the independent
    # reserve when choosing between the routed alternatives.
    cmd.extend(["--set", "synth.dr.hold_target_percent=0.07", "--set", f"synth.clock.fallback.hold_percent={hold_percent}"])
    if preview:
        cmd.extend(["--set", "synth.clock.fallback.plan_first=true"])
    return subprocess.run(
        cmd + [arg for flag in settings for arg in ("--set", flag)], cwd=root, text=True, capture_output=True, check=False
    )


class Layout:
    """A placement whose arms relate as a case needs it.

    Which bank fails hold first, and whether another clock tree helps it, follows
    from where the placer put the registers. Route the three arms without a
    violation for several lengths of the global placement and take the first one that
    fits. Their slack follows the early arrival one to one on a fixed route."""

    def __init__(self, fits, data=False, first_steps=96):
        self.data = data
        self.relaxed = 0.6 if data else 0.45
        # Try a grid with the needed slack separation first. Other builds
        # may place the bank differently, so still check the full range.
        for self.steps in dict.fromkeys([first_steps, *range(96, 224, 4)]):
            # Reserve a whole critical path so the calibration measures all three alternatives.
            proc = launch(root / f"relaxed_{data}_{self.steps}", self.relaxed, 3, 100, self.steps, data=data)
            assert proc.stdout.strip(), proc.stderr
            path = Path(proc.stdout.strip())
            trials = {t["mode"]: t for t in json.loads(path.read_text())["trials"]}
            assert list(trials) == ["keep", "local", "bypass"] and all(t["reject"] == ["hold"] for t in trials.values()), trials
            self.hold = {mode: t["hold_ps"] for mode, t in trials.items()}
            keep = trials["keep"]
            # Scale the requested ps reserve to the measured reference path. Each alternative
            # applies that same percentage to its own critical path.
            self.ps_per_percent = driver["delay_ps"]("1%", keep)
            self.early, self.slow = keep["limiting_hold"][1].split("[")[0], keep["worst_path"][-1].split("[")[0]
            slacks = json.loads((path.parent / "keep/timing.json").read_text())["designs"][0]["endpoint_slacks"]
            first, second = sorted(1000 * e["hold"] for e in slacks if e.get("hold") is not None)[:2]
            self.gap = second - first
            if self.early != self.slow and min(self.hold.values()) > 2 and fits(self):
                return
        raise AssertionError("no placement fits")

    def arrival(self, hold, mode="keep"):
        """The arrival at which this arm ends with this hold slack (ps)."""
        return round(self.relaxed - (self.hold[mode] - hold) / 1000, 4)


def search(layout, early, limit, expected, warm=False, reserve=10, preview=False, result=None):
    data = layout.data
    work = root / f"{layout.steps}_{early}"
    link = work / "clock_fallback/selected"
    prior = link.resolve()
    proc = result or launch(work, early, limit, reserve / layout.ps_per_percent, layout.steps, preview, data)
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
    assert keep["worst_path"][-1].startswith(layout.slow + "[")
    recovery = keep["recovery"]
    assert recovery["check"] == "hold" and recovery["pin"] == keep["limiting_hold"][1]
    assert recovery["pin"].startswith(layout.early + "[") and recovery["pin"].endswith(":D")
    assert keep["control_origin"][recovery["gate"]] == keep["control"]
    local = "routed_local" if preview else "local"
    if local in trials:
        bank = sorted(f"{layout.early}[{bit}]" for bit in range(12))
        assert keep["gate_members"][recovery["gate"]] == trials[local]["bypass_bits"] == bank
        assert len(trials[local]["controls"]) == 2
    return trials


if sys.argv[1:] == ["preview"]:
    # There is budget for only one alternative after the two forecasts
    # and the routed reference. Neither forecast identified the early bank alone.
    def fits(layout):
        if layout.hold["local"] < layout.hold["keep"] + 14:
            return False
        early = layout.arrival(-4)
        layout.forecast = launch(root / f"{layout.steps}_{early}", early, 4, 10 / layout.ps_per_percent, layout.steps, preview=True, data=True)
        reference, bypass = json.loads(Path(layout.forecast.stdout.strip()).read_text())["previews"]
        return not reference["risks"] and "hold" in bypass["risks"]

    layout = Layout(fits, data=True)
    early = layout.arrival(-4)
    cold = search(layout, early, 4, "routed_local", preview=True, result=layout.forecast)
    assert cold["routed_local"]["hold_ps"] >= 10
    warm = search(layout, early, 4, "routed_local", preview=True, warm=True)
    for mode in cold:
        assert cold[mode]["sha256"]["route/routed.def"] == warm[mode]["sha256"]["route/routed.def"]
    raise SystemExit(0)

if not sys.argv[1:]:
    # Bank 0 also sees an early data edge, so it fails hold whichever bank PCRS delays.
    layout = Layout(lambda at: at.hold["local"] > at.hold["keep"] + 12 and at.hold["bypass"] < at.hold["keep"] + 6, data=True)
    assert layout.early == "payload0"
    early = layout.arrival(-4)
    cold = search(layout, early, 3, "local", reserve=5)
    assert cold["local"]["hold_ps"] >= 5 and cold["bypass"]["reject"] == ["hold"]
    warm = search(layout, early, 2, "local", warm=True, reserve=5)
    for mode, trial in warm.items():
        assert trial["sha256"]["route/routed.def"] == cold[mode]["sha256"]["route/routed.def"]
    search(layout, early, 1, None, warm=True, reserve=5)
if sys.argv[1:] == ["controls"]:
    # Leave both the reference and local above the 2 ps repair target and below the
    # reserve. Otherwise a last-resort repair can lift local over the reserve too.
    layout = Layout(lambda at: at.hold["bypass"] > max(at.hold["keep"], at.hold["local"]) + 12, first_steps=132)
    worst, best = sorted((layout.hold["keep"], layout.hold["local"]))
    reserve = round((best + layout.hold["bypass"]) / 2 - worst) + 8
    tight = search(layout, layout.arrival(8 + layout.hold["keep"] - worst), 3, "bypass", reserve=reserve)
    assert 2 <= tight["keep"]["hold_ps"] < reserve
    assert 2 <= tight["local"]["hold_ps"] < reserve <= tight["bypass"]["hold_ps"] and tight["local"]["reject"] == ["hold"]
    # A few ps earlier one endpoint of the reference is below the 2 ps target. It has no setup room at its own pin and shares its
    # start net with no other failing endpoint (synth.dr.hold_min_share=2): the last resort repairs it there.
    layout = Layout(lambda at: at.gap > 6)
    proc = launch(root / "alone", layout.arrival(0), 1, 0, layout.steps)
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
