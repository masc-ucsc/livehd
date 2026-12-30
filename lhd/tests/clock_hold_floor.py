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
from clock_fixture import fastest_legal, library, placement

driver = runpy.run_path("lhd/clock_fallback.py")
root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
lib, tech, lef = library(root)
source = root / "bank.prp"
bank = """pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg word:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance { word = if valid_in { d } else { 0b? } }
  q = word
}
"""
sdc = root / "signals.sdc"


def constrain(valid_in):
    """The bypassed gate ignores valid_in, so only the original one can miss setup on it."""
    sdc.write_text(
        "create_clock -name clk -period 0.2 [get_ports clk]\n"
        "set_input_delay -clock clk 0.013 [get_ports advance]\n"
        "set_input_delay -clock clk 0.0245 [get_ports rst]\n"
        f"set_input_delay -clock clk {valid_in} [get_ports valid_in]\n"
        "set_input_delay -clock clk 0.17 [get_ports d]\n"
        "set_output_delay -clock clk 0.01 [all_outputs]\n"
    )


def run(margin, edit, winner="fastest", late=False, rcx=False):
    constrain(0.195 if late else 0.03)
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
        # The hold windows below are a few ps wide: keep the mapped structure they were measured on,
        # and the slack the reset arrival leaves the D pins.
        "pass.bsyn.topology=xag",
        *placement(hold=1.5),
        "synth.clock.gate_min_bits=4",
        "synth.clock.tree.leaf_pull=1",
        "synth.place.iterations=46",
        "synth.place.grid.density=8",
        "synth.place.pcrs.reset_pipeline=false",
        "synth.dr.hold_max_area_frac=0.8",
        "synth.dr.hold_target_percent=1",
        "synth.clock.tree.skew_period_fraction=0.06",
        f"synth.clock.tree.skew_hold_margin_percent={margin}",
    ]
    cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--workdir", work, "--set", "synth.clock.fallback.plan_first=true"]
    if rcx:
        cmd.extend(["--set", "synth.dr.spef=winner.spef"])
    proc = subprocess.run(
        cmd + [arg for flag in settings for arg in ("--set", flag)], cwd=root, text=True, capture_output=True, check=False
    )
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    if winner == "fastest":
        winner = fastest_legal(report)
    assert proc.returncode == int(winner is None) and report["selected"] == winner, (proc.stderr, report)
    assert link.resolve(strict=True) == (path.parent / winner if winner else previous)
    for key, prefix in (("previews", "preview_"), ("trials", "")):
        for trial in report[key]:
            folder = path.parent / (prefix + trial["mode"])
            tree = json.loads((folder / "pcrs_clock.json").read_text())
            hold = trial["pcrs_hold"]
            skew = tree["useful_skew"]
            assert hold["margin_ps"] == skew["hold_margin_ps"]
            if margin == "auto":
                assert hold["margin_ps"] == report["pcrs_hold_margin_ps"] > 7
            else:
                assert hold["margin_ps"] == float(margin) / 100 * skew["reference_path_ps"]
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


# The automatic reserve is 7.8 ps here. The replacement gate moves the clock of
# the D pins and leaves them 5.5 ps or more.
for setting in sys.argv[1:] or ("auto", "2.25"):
    initial = run(setting, False, "keep" if setting == "auto" else "fastest")
    assert not initial["keep"]["pcrs_hold"]["violations"]
    # The late valid_in alone keeps the source, so that the edit after it can reuse the placement.
    winner = None if setting == "auto" else "bypass"
    run(setting, False, winner, late=True)
    for warm in (False, True):
        trials = run(setting, True, winner, late=True)
        keep, bypass = trials["keep"], trials["bypass"]
        assert "setup" in keep["reject"]
        assert keep["physical_hit"] == bypass["physical_hit"] == warm
        assert keep["placement_seed_reused"] == bypass["placement_seed_reused"] == (not warm)
        # All timing checks of the replacement are positive. Some D pins
        # still lost slack below the automatic PCRS reserve.
        hold = bypass["pcrs_hold"]
        assert bypass["setup_ps"] > 0 and bypass["hold_ps"] > 4.5
        if setting == "auto":
            assert bypass["hold_ps"] < hold["margin_ps"]
            assert bypass["reject"] == ["endpoint_hold_margin"] and 0 < hold["violations"] < 8
            worst = hold["worst"]
            assert worst["pin"] == worst["reference_pin"] in {f"word[{bit}]:D" for bit in range(8)}
            assert worst["corner"] == bypass["timing_corners"][-1]
            assert any(v["shortfalls"] for v in bypass["timing_views"] if v["check"] == "hold")
            assert all(v["shortfalls"] <= hold["violations"] for v in bypass["timing_views"] if v["check"] == "hold")
            assert 4.5 < worst["trial_ps"] < worst["floor_ps"] == min(worst["reference_ps"], hold["margin_ps"])
            assert worst["shortfall_ps"] == worst["floor_ps"] - worst["trial_ps"]
        else:
            assert not bypass["reject"] and not hold["violations"]


if not sys.argv[1:] or "auto" in sys.argv:
    # The same loss is found with the parasitics of the routed wires, and the
    # original gate stays selected.
    extracted = run("auto", True, "keep", rcx=True)
    assert extracted["bypass"]["setup_ps"] > 0 and extracted["bypass"]["hold_ps"] > 3
    assert extracted["bypass"]["reject"] == ["endpoint_hold_margin"]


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

# The pin minimum also improves, from 8 to 9, when the nonlimiting edge of
# one D pin falls from 14 to 9. That edge keeps its own floor.
before, after = fixture(one, {"g:E": 25, "a:D": 8}), fixture(one, {"g:E": 25, "a:D": 9})
before["timing_views"][0]["slack_ps"]["a:D"] = 14
after["timing_views"][1]["slack_ps"]["a:D"] = 11
check(before, after, "a:D", "a:D", 14)
assert after["pcrs_hold"]["worst"]["edge"] == "rise"
