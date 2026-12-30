#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Price physical clock copies before BSYN, route the winner and repeat a late-tree forecast."""

import json
import os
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
sdc.write_text(
    "create_clock -name clk -period 3 [get_ports clk]\n"
    "set_input_delay -clock clk 0.55 [get_ports {advance d rst}]\n"
    "set_input_delay -clock clk 2.45 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)
options = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    "synth.backsynth.virtual_buffers=true",  # the layouts do not follow how the mapper builds trees
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    *CLOCK_PLACEMENT,
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.clock.tree.skew_period_fraction=0.20",
]


def read(path):
    return json.loads(path.read_text())


def search(late, *, iterations=100):
    flags = [*options, f"synth.place.iterations={iterations}", "synth.place.grid.density=8", "synth.clock.tree.after_gr=" + str(late).lower()]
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
            "--set", "synth.clock.fallback.feedback=true",
            *[item for opt in flags for item in ("--set", opt)],
        ],
        cwd=root,
        text=True,
        capture_output=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    path = Path(proc.stdout.strip())
    result = read(path)
    trials = {t["mode"]: t for t in result["trials"]}
    trial = trials["feedback"]
    assert trial.get("proof") == "proven-full" and "sha256" in trial, trial
    assert result["selected"] == max((t for t in trials.values() if not t["reject"]), key=lambda t: t["setup_ps"])["mode"]
    old = read(path.parent / "keep/synth.json")["qor"]
    new = read(path.parent / "feedback/synth.json")["qor"]
    assert "clock_feedback" not in old
    assert "clock_pilot_bsyn" not in old
    pilot_stats = new["clock_pilot_bsyn"]
    assert pilot_stats["calls"] > 0 and pilot_stats["work"] > 0
    assert all(c["seed"]["insertion_reserve_ps"] > 0 for c in pilot_stats["clock_controls"])
    plan = new["clock_feedback"]
    assert len(plan["sinks"]) == trial["projected_sinks"]
    assert all(min(v["corners"][0]["arrival_ps"]) > 0 and min(v["corners"][0]["slew_ps"]) > 0 for v in plan["sinks"].values())
    baseline = {c["pin"]: c["seed"] for c in old["bsyn"]["clock_controls"]}
    for row in new["bsyn"]["clock_controls"]:
        before, after = baseline[row["pin"]], row["seed"]
        assert before["insertion_reserve_ps"] > 0 and after["insertion_reserve_ps"] == 0
        assert after["checks_complete"] and after["path"]["required_ps"] != before["path"]["required_ps"]
        assert after["minimum"]["required_ps"] != before["minimum"]["required_ps"]
    pilot = root / "clock_fallback/work/feedback/synth/clock_plan/synth"
    assert (pilot / "place/pcrs_clock.json").exists() and not (pilot / "route/routed.def").exists()
    return result["selected"], trials, plan


source.write_text("""pub mod top(advance:Bool, clk:Clock, d:U16, rst:Reset, valid_in:Bool) -> (q:U16@[]) {
  reg payload:U16:[clock_pin=clk, reset_pin=rst] = 0
  q = payload
  if advance and valid_in { payload = d }
}
""")
if sys.argv[1:] != ["pilot"]:
    # At this placement budget feedback improves setup over keep, short and parent.
    winner, arms, forecast = search(False, iterations=120)
    assert winner == "feedback" and arms[winner]["setup_ps"] > arms["keep"]["setup_ps"]
    assert len(forecast["sinks"]) == 17 and len(forecast["copies"]) == 1
    donor = next(iter(forecast["copies"].values()))
    assert sum(s["gate"] == donor for s in forecast["sinks"].values()) == 16
    (cost,) = forecast["controls"][donor + ":GATE"]
    assert cost["wire_ff"] > 0 and abs(cost["extra_pin_ff"] - 1.83) < 0.001
    assert 0 < cost["hold_delay_ps"] < cost["delay_ps"]

# Change the binding, SDC and clock stage in the same workdir. Warming
# the provisional placement used to shift the final deadlines on this case.
source.write_text("""pub mod top(advance:Bool, clk:Clock, d0:U12, d1:U12, rst:Reset, permit0:Bool, permit1:Bool) -> (q0:U12@[], q1:U12@[]) {
  reg payload0:U12:[clock_pin=clk, reset_pin=rst] = 0
  q0 = payload0
  if advance { payload0 = if permit0 { d0 } else { 0b? } }
  reg payload1:U12:[clock_pin=clk, reset_pin=rst] = 0
  q1 = payload1
  if advance { payload1 = if permit1 { d1 } else { 0b? } }
}
""")
sdc.write_text(sdc.read_text().replace("advance d rst", "advance d0 d1 rst permit0").replace("valid_in", "permit1"))
options[-1] = "synth.clock.tree.skew_period_fraction=0.05"
if sys.argv[1:] != ["pilot"]:
    for repeat in range(3):
        winner, arms, forecast = search(True)
        trial = arms["feedback"]
        assert len(forecast["sinks"]) == 26 and len(forecast["controls"]) == 2 and not forecast["copies"]
        assert trial["physical_hit"] == bool(repeat), trial
        snapshot = (
            winner,
            forecast,
            trial["setup_ps"],
            trial["hold_ps"],
            trial["sha256"]["route/routed.def"],
        )
        if repeat == 0:
            cold = snapshot
        else:
            assert snapshot == cold

if sys.argv[1:] != ["replay"]:
    # The tighter bank has enough remaining BSYN work that an adaptive pilot
    # used to continue its search and generate a different clock prediction.
    source.write_text(source.read_text().replace("U12", "U8"))
    sdc.write_text(sdc.read_text().replace("period 3", "period 2").replace("0.55", "0.3").replace("2.45", "1.95"))
    for repeat in range(2):
        winner, arms, forecast = search(False)
        trial = arms["feedback"]
        assert len(forecast["sinks"]) == 18 and trial["physical_hit"] == bool(repeat)
        assert winner != "feedback" and "setup" in trial["reject"]
        if repeat == 0:
            cold_plan = forecast
        else:
            assert forecast == cold_plan
