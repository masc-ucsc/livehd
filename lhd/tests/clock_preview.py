#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Rank predicted clock changes, then qualify and publish only routed implementations."""

import hashlib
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
options = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    "synth.backsynth.virtual_buffers=true",  # the layouts do not follow how the mapper builds trees
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    "pass.bsyn.topology=mixed",  # The forecast and routed winners depend on this data path.
    *CLOCK_PLACEMENT,
    "synth.place.cell_repulsion.start=0.3",  # the forecasts below are those of this layout
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=84",
    "synth.place.grid.density=9",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    # Keep the nominal feedback route below reserve when repair would cost setup slack.
    "synth.dr.hold_setup_tolerance_percent=0.1",
    "synth.clock.tree.skew_period_fraction=0.06",  # the feedback trial moves the clock by about 105 ps
]


def read(path):
    return json.loads(path.read_text())


def run(work, winner, *args):
    selected = work / "clock_fallback/selected"
    previous = selected.resolve()
    cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--set", "synth.clock.fallback.plan_first=true", "--workdir", work]
    if not any("fallback.hold_percent=" in item for item in args):
        args = (*args, "--set", "synth.clock.fallback.hold_percent=0.5")
    result = subprocess.run(
        cmd + [item for opt in options for item in ("--set", opt)] + list(args),
        cwd=root,
        text=True,
        capture_output=True,
        check=False,
    )
    assert result.returncode == int(winner is None), result.stderr
    path = Path(result.stdout.strip())
    report = read(path)
    assert report["selected"] == winner, report
    assert selected.resolve() == (path.parent / winner if winner else previous)
    previews = {t["mode"]: t for t in report["previews"]}
    trials = {t["mode"]: t for t in report["trials"]}
    assert list(trials) == report["route_order"][: len(trials)]
    steps = [s["result"] for s in report["commands"] if s["result"].endswith("/synth.json")]
    assert steps == [f"preview_{m}/synth.json" for m in previews] + [f"{m}/synth.json" for m in trials]
    for name, t in previews.items():
        folder = path.parent / ("preview_" + name)
        q = read(folder / "synth.json")["qor"]
        assert q["kind"] == "clock_preview" and not t["reject"] and "proof" not in t
        assert ("clock_pilot_bsyn" in q) == name.endswith("feedback")
        if name.endswith("feedback"):
            assert q["clock_pilot_bsyn"]["calls"] > 0 and q["clock_pilot_bsyn"]["work"] > 0
        assert t["frame_sha256"] == hashlib.sha256((folder / "preview.def").read_bytes()).hexdigest()
        assert t["setup_ps"] == q["clock_audit"]["setup_wns_ps"]
        assert t["worst_path"][-1] == q["setup_summary"]["worst_setup"]["endpoint"]
        assert not (work / "clock_fallback/work" / folder.name / "synth/clock_preview/synth/route/routed.def").exists()
    for name, t in trials.items():
        assert t["proof"] == "proven-full" and not t["estimated_nets"]
        assert (path.parent / name / "route/routed.def").is_file()
    return previews, trials, path.parent


source.write_text("""pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg payload:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and !valid_in { payload = d }
  q = payload
}
""")
# `valid_in` is so late that the feedback search, which knows the clock arrivals,
# cannot meet setup at once and has to use them. It ends some 90 ps ahead.
# Hold follows the other arrival one to one. At 0.406 the feedback trial misses
# the 10 ps reserve by about 7 ps with nominal wires and clears it by about 12 ps
# with extracted ones, so neither verdict hangs on a placement detail.
sdc.write_text(
    "create_clock -name clk -period 2 [get_ports clk]\n"
    "set_input_delay -clock clk 0.406 [get_ports {advance d rst}]\n"
    "set_input_delay -clock clk 2.065 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)
# The extracted comparison needs only the cold reference. Keep replay
# and failed publication together in a single working directory.
group = sys.argv[1] if len(sys.argv) > 1 else "all"
for repeat in range({"alternatives": 0, "rcx": 1}.get(group, 2)):
    plans, trials, folder = run(root, "short", "--set", "synth.clock.fallback.feedback=true")
    assert list(trials) == ["keep", "short_feedback", "short"]
    assert not plans["short_feedback"]["risks"] and plans["short_feedback"]["setup_ps"] > plans["short"]["setup_ps"]
    assert trials["short_feedback"]["reject"] == ["hold"] and trials["short_feedback"]["hold_ps"] < 10
    assert trials["short"]["late_loads"] == trials["short"]["data"] and not trials["short"]["reject"]
    assert all(t["physical_hit"] == bool(repeat) for t in trials.values())
    ids = {k: (t["frame_sha256"], t["audit_sha256"]) for k, t in plans.items()}
    if not repeat:
        cold = ids
    else:
        assert ids == cold

if group in ("rcx", "all"):
    # Compare both scoring paths on the same bank. RCX must reach the search,
    # the forecast and the delivered route. Re-extraction cannot silently start
    # the next placement from the previous candidate's final coordinates.
    nominal = plans["keep"]
    original = read(folder / "preview_keep/pcrs_clock.json")["useful_skew"]
    for run_number, incremental in enumerate(("true", "true", "false")):
        estimates, routes, extracted = run(
            root / "rcx", "short_feedback", "--set", "synth.clock.fallback.feedback=true", "--set", "synth.dr.spef=winner.spef", "--set", "synth.clock.tree.incremental_trials=" + incremental
        )
        assert estimates["keep"]["frame_sha256"] == nominal["frame_sha256"]
        assert estimates["keep"]["setup_ps"] != nominal["setup_ps"]
        search = read(extracted / "preview_keep/pcrs_clock.json")["useful_skew"]
        assert search["placement_rcx"] and not search["rcx_fallback_nets_total"]
        assert search["unbalanced_setup_ps"] != original["unbalanced_setup_ps"]
        assert bool(search["incremental_trials"]) == (incremental == "true")
        assert all(t["clock_rc"].startswith("rcx:placement_flute:") for t in estimates.values())
        assert routes["keep"]["reject"] == ["setup"]
        assert routes["short_feedback"]["hold_ps"] >= 10 and not routes["short_feedback"]["reject"]
        signatures = {}
        for name, trial in routes.items():
            assert not trial["physical_hit"]
            rc = read(extracted / name / "timing.json")["designs"][0]["parasitics"]
            assert rc["model"] == "detailed_route_rcx" and not rc["approximate"]
            assert rc["identity"] == trial["rcx_identity"]
            spef = (extracted / name / "routed.spef").read_bytes()
            if name == "short_feedback":
                assert (root / "winner.spef").read_bytes() == spef
            assert spef.count(b"*D_NET ") == rc["nets"] > 0
            assert hashlib.sha256(spef).hexdigest() == trial["sha256"]["routed.spef"]
            signatures[name] = [trial["sha256"][path] for path in ("route/routed.def", "route/clock_audit.json", "routed.spef")]
        hashes = {k: (v["audit_sha256"], v["clock_rc"]) for k, v in estimates.items()}
        if not run_number:
            reference = signatures, hashes
        else:
            assert (signatures, hashes) == reference

if group in ("selection", "all"):
    # Failure must leave the prior generation intact, even when every preview completed.
    plans, trials, _ = run(root, None, "--set", "synth.clock.fallback.hold_percent=2000")
    assert all("hold" in t["reject"] for t in trials.values())
    assert (root / "clock_fallback/selected").resolve() == folder / "short"

    # There is room to route the forecast winner but its hold violation exhausts
    # the budget. A preview alone must never displace the previous selection.
    plans, trials, failed = run(root, None, "--set", "synth.clock.fallback.feedback=true", "--set", "synth.clock.fallback.pass_limit=10")
    budget = read(failed / "selection.json")["pass_budget"]
    assert budget["charged"] == budget["limit"] == 10
    assert list(trials) == ["keep", "short_feedback"] and trials["short_feedback"]["reject"] == ["hold"]
    assert {"mode": "short", "preview": False, "passes": 1} in budget["skipped"]
    assert (root / "clock_fallback/selected").resolve() == folder / "short"

if group not in ("alternatives", "all"):
    raise SystemExit(0)

# A skipped pilot still leaves room for a cheaper alternative and both routes.
plans, trials, limited = run(root, "short", "--set", "synth.clock.fallback.feedback=true", "--set", "synth.clock.fallback.pass_limit=4")
report = read(limited / "selection.json")
assert list(plans) == list(trials) == ["keep", "short"]
assert report["pass_budget"]["charged"] == 4 and report["settings"]["synth.place.area_restarts"] == "0"
assert {"mode": "feedback", "preview": True, "passes": 2} in report["pass_budget"]["skipped"]

source.write_text("""pub mod top(advance:Bool, clk:Clock, d0:U12, d1:U12, rst:Reset, permit0:Bool, permit1:Bool) -> (q0:U12@[], q1:U12@[]) {
  reg payload0:U12:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance { payload0 = if permit0 { d0 } else { 0b? } }
  q0 = payload0
  reg payload1:U12:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance { payload1 = if permit1 { d1 } else { 0b? } }
  q1 = payload1
}
""")
sdc.write_text(
    "create_clock -name clk -period 3 [get_ports clk]\n"
    "set_input_delay -clock clk 0.55 [get_ports {advance d0 d1 rst permit0}]\n"
    "set_input_delay -clock clk 2.45 [get_ports permit1]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)
plans, trials, folder = run(root / "pair", "local", "--set", "synth.clock.fallback.feedback=true", "--set", "synth.clock.tree.after_gr=true")
assert list(trials) == ["keep", "local"] and {"local_feedback", "bypass", "ungated"} <= plans.keys()
assert "arrival" in plans["ungated"]["risks"]
assert set(trials["local"]["bypass_bits"]) == {f"payload1[{i}]" for i in range(12)}
assert read(folder / "preview_local_feedback/synth.json")["qor"]["clock_feedback"]["controls"]
