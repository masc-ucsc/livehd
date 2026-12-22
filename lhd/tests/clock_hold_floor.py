#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""PCRS hold floors follow each endpoint through changes to a gated bank."""

import json
import os
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import CLOCK_PLACEMENT, seq_library

driver = runpy.run_path("lhd/clock_fallback.py")
root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
source = root / "bank.prp"
bank = """pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg word:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance { word = if valid_in { d } else { 0b? } }
  q = word
}
"""
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 2 [get_ports clk]\n"
    "set_input_delay -clock clk 0.3088 [get_ports {advance rst}]\n"
    "set_input_delay -clock clk 0.3 [get_ports valid_in]\n"
    "set_input_delay -clock clk 1.8 [get_ports d]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)


def run(margin, edit, winner, rcx=False):
    work = root / ("rcx" if rcx else margin)
    link = work / "clock_fallback/selected"
    previous = link.resolve()
    source.write_text(bank.replace("if advance", "if !advance") if edit else bank)
    settings = [
        f"synth.liberty={lib}",
        f"synth.sdc={sdc}",
        "synth.rcx_rules=",
        f"synth.lef={tech},{lef}",
        "synth.covers=false",
        # The hold windows below are a few ps wide: keep the mapped structure they were measured on.
        "pass.backsynth.topology=best",
        *CLOCK_PLACEMENT,
        "synth.clock.gate_min_bits=4",
        "synth.clock.tree.leaf_pull=1",
        f"synth.place.iterations={70 if rcx else 43}",
        "synth.place.grid.density=8",
        "synth.place.pcrs.reset_pipeline=false",
        "synth.dr.hold_max_area_frac=0.8",
        f"synth.clock.tree.skew_hold_margin_ps={margin}",
    ]
    # With the gate named from word, the polarity edit puts keep below 11 ps
    # and bypass between 11 and 12 ps. A different bit loses slack on both
    # edges just above the explicit floor. The extracted trial uses 9 ps.
    reserve = "9" if rcx else "11" if edit else "5"
    cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--workdir", work, "--set", "synth.clock.fallback.plan_first=true", "--set", f"synth.clock.fallback.hold_ps={reserve}"]
    if rcx:
        cmd.extend(["--set", "synth.dr.spef=winner.spef"])
    proc = subprocess.run(
        cmd + [arg for flag in settings for arg in ("--set", flag)], cwd=root, text=True, capture_output=True, check=False
    )
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    assert proc.returncode == int(winner is None) and report["selected"] == winner, (proc.stderr, report)
    assert link.resolve(strict=True) == (path.parent / winner if winner else previous)
    for key, prefix in (("previews", "preview_"), ("trials", "")):
        for trial in report[key]:
            folder = path.parent / (prefix + trial["mode"])
            tree = json.loads((folder / "pcrs_clock.json").read_text())
            hold = trial["pcrs_hold"]
            assert hold["margin_ps"] == tree["useful_skew"]["hold_margin_ps"] == report["pcrs_hold_margin_ps"]
            assert hold["margin_ps"] > 10 if margin == "auto" else hold["margin_ps"] == float(margin)
            assert hold["checks"] == (24 if trial["mode"] == "ungated" else 17)
            if prefix:
                audit = json.loads((folder / "synth.json").read_text())["qor"]["clock_audit"]
            else:
                assert trial["proof"] == "proven-full" and trial["route_verify"]["complete"]
                audit = json.loads((folder / "route/clock_audit.json").read_text())
            assert hold["slack_ps"] == {pin["pin"]: pin["hold_ps"] for pin in driver["endpoints"](audit)}
            views = [v for v in trial["timing_views"] if v["check"] == "hold"]
            assert [v["edge"] for v in views] == ["rise", "fall"]
            for view in views:
                assert view["comparisons"] == hold["checks"]
                assert view["slack_ps"] == {
                    pin["pin"]: pin["corners"][-1][f"hold_{view['edge']}_ps"] for pin in driver["endpoints"](audit)
                }
    return {t["mode"]: t for t in report["trials"]}


for setting in ("auto", "12"):
    initial = run(setting, False, "keep")
    assert not initial["keep"]["pcrs_hold"]["violations"]
    for warm in (False, True):
        trials = run(setting, True, None if setting == "auto" else "bypass")
        keep, bypass = trials["keep"], trials["bypass"]
        assert keep["hold_ps"] < 11 < bypass["hold_ps"]
        assert keep["physical_hit"] == bypass["physical_hit"] == warm
        assert keep["placement_seed_reused"] == bypass["placement_seed_reused"] == (not warm)
        # WNS improved and all timing checks are positive. One D pin
        # still lost slack below the automatic PCRS reserve.
        hold = bypass["pcrs_hold"]
        if setting == "auto":
            assert bypass["reject"] == ["endpoint_hold_margin"] and hold["violations"] == 1
            worst = hold["worst"]
            assert worst["pin"] == worst["reference_pin"] == "word[4]:D"
            assert worst["edge"] == "rise"
            assert worst["corner"] == bypass["timing_corners"][-1]
            assert all(v["shortfalls"] == 1 for v in bypass["timing_views"] if v["check"] == "hold")
            assert 12 < worst["trial_ps"] < worst["floor_ps"] == worst["reference_ps"] < hold["margin_ps"]
            assert worst["shortfall_ps"] == worst["floor_ps"] - worst["trial_ps"]
        else:
            assert not bypass["reject"] and not hold["violations"] and bypass["hold_ps"] < 12


# Detailed RCX exposes a loss on the nonlimiting transition. Every
# individual pin minimum passes the old check, and WNS improves.
extracted = run("auto", True, "keep", rcx=True)
keep, bypass = extracted["keep"], extracted["bypass"]
assert bypass["hold_ps"] > keep["hold_ps"] > 9 and bypass["reject"] == ["endpoint_hold_margin"]
hold = bypass["pcrs_hold"]
worst = hold["worst"]
assert worst["edge"] == "rise" and worst["trial_ps"] < worst["floor_ps"] < hold["margin_ps"]
assert hold["slack_ps"][worst["pin"]] > keep["pcrs_hold"]["slack_ps"][worst["reference_pin"]]
assert all(not view["shortfalls"] for view in bypass["timing_views"] if view["edge"] == "fall")


def fixture(gates, slacks, copies=None):
    values = {"a:D": 10, "b:D": 11, "q": 12, **slacks}
    return {
        "data": ["a:D", "b:D"],
        "outputs": ["q"],
        "clock_drivers": {"a": [], "b": []},
        "gate_members": gates,
        "control_origin": {pin: (copies or {}).get(pin, pin) for pin in gates},
        "pcrs_hold": {"margin_ps": 20, "slack_ps": values},
        "timing_views": [
            dict(check="hold", corner="fast", edge=edge, slack_ps=values.copy()) for edge in ("rise", "fall")
        ],
        "reject": [],
    }


def check(before, after, source, target, floor):
    driver["bind_replacements"](after, before)
    driver["compare_endpoint_views"](after, before)
    worst = after["pcrs_hold"]["worst"]
    assert after["reject"] == ["endpoint_hold_margin"]
    assert (worst["reference_pin"], worst["pin"], worst["floor_ps"]) == (source, target, floor)


# Existing gates below the margin keep their own floor. A new copy
# needs the full margin. A merged gate inherits both old obligations.
one = {"g:E": ["a", "b"]}
two = {"g:E": ["a"], "h:E": ["b"]}
check(fixture(one, {"g:E": 8}), fixture(two, {"g:E": 8, "h:E": 15}, {"h:E": "g:E"}), "g:E", "h:E", 20)
check(fixture(two, {"g:E": 8, "h:E": 18}), fixture(one, {"g:E": 15}), "h:E", "g:E", 18)
check(fixture(one, {"g:E": 22}), fixture({"g:E": ["a"]}, {"g:E": 22}), "g:E", "b:D", 20)
short = fixture(one, {"g:E": 25})
short["late_loads"] = ["a:D"]
check(fixture(one, {"g:E": 17}), short, "g:E", "a:D", 17)
check(fixture(one, {"g:E": 25}), fixture(one, {"g:E": 25, "q": 11}), "q", "q", 12)

# A merge improves the pin minimum from 8 to 9 but loses 3 ps on the
# second donor's rising edge. Keep that obligation through the merge.
before, after = fixture(two, {"g:E": 7, "h:E": 8}), fixture(one, {"g:E": 9})
before["timing_views"][0]["slack_ps"]["h:E"] = 19
after["timing_views"][0]["slack_ps"]["g:E"] = 16
check(before, after, "h:E", "g:E", 19)
assert after["pcrs_hold"]["worst"]["edge"] == "rise"
assert after["pcrs_hold"]["worst"]["shortfall_ps"] == 3
assert after["timing_views"][1]["shortfalls"] == 0
