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
from sky130_fixture import CLOCK_PLACEMENT, lib_cell, seq_library

root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
source = root / "bank.prp"
source.write_text("""pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg payload:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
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
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    "synth.covers=false",
    *CLOCK_PLACEMENT,
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=80" if sys.argv[1:] == ["data"] else "synth.place.iterations=60",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.8",
]


def write_fast(scale):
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


def run(scale, warm, damage=None, late_data=False):
    write_fast(scale)
    link = root / group / "clock_fallback/selected"
    if damage:
        previous = link.resolve(strict=True)
        # Finite slacks can come from borrowed arcs or time a different
        # state machine from the one used for the nominal proof.
        model = fast.read_text()
        master, before, after = {
            "hold": ("dlclkp_1", "hold_rising", "hold_falling"),
            "delay": ("dlclkp_1", '"combinational"', '"combinational_rise"'),
            "gate": ("dlclkp_1", "(CLK*M0)", "(CLK*!M0)"),
            "table": ("dlclkp_1", "L H : - : H", "L H : - : L"),
            "role": ("dlclkp_1", "clock_gate_enable_pin", "clock_gate_test_pin"),
            "flop": ("dfxtp_1", 'next_state : "D"', 'next_state : "!D"'),
            "logic": ("nand2_1", "(!A) | (!B)", "(A&B)"),
        }[damage]
        cell = lib_cell(model, "sky130_fd_sc_hd__" + master)
        assert before in cell
        fast.write_text(model.replace(cell, cell.replace(before, after)))
    cmd = [
        compiler,
        "synth",
        "clock-fallback",
        source,
        "--top",
        "top",
        "--workdir",
        root / group,
        "--set", "synth.clock.fallback.plan_first=true",
        # Late data leaves bypass at 9.65 or 10.15 ps across builds.
        # Keep both below the reserve while keep has over 24 ps.
        *(["--set", "synth.clock.fallback.hold_ps=15"] if late_data else []),
        *[arg for value in settings for arg in ("--set", value)],
    ]
    proc = subprocess.run(cmd, cwd=root, text=True, capture_output=True, check=False)
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    if damage:
        assert proc.returncode == 1 and report["selected"] is None and link.resolve(strict=True) == previous
        assert not report["trials"]
        qor = json.loads((path.parent / "preview_keep/synth.json").read_text())["qor"]
        stats = qor["bsyn"]
        assert stats["budget_reason"] == "incomplete_clock_checks" and not stats["trials"] and not stats["commits"]
        if damage not in ("hold", "delay"):
            conflict = stats["model_conflict"]
            assert master in conflict and fast.name in conflict and conflict in report["error"]
            if damage != "logic":
                assert master in qor["clock_audit"]["model_conflict"]
            (control,) = stats["clock_controls"]
            assert control["seed"]["setup"] == "model_conflict" and not control["seed"]["checks_complete"]
            return
        assert f"missing {damage} arc" in report["error"]
        (arc,) = qor["clock_audit"]["borrowed_arcs"]
        assert arc["kind"] == damage and arc["from"].endswith(":CLK")
        assert arc["to"].endswith(":GATE" if damage == "hold" else ":GCLK")
        assert Path(arc["corner"]).name == fast.name and arc["to"] in report["error"]
        if damage == "hold":
            (control,) = stats["clock_controls"]
            assert control["seed"]["hold"] == "borrowed_arc" and not control["seed"]["checks_complete"]
        return
    if late_data:
        assert proc.returncode == 0 and report["selected"] == "keep", (proc.stderr, report)
        keep = next(t for t in report["trials"] if t["mode"] == "keep")
        preview = next(t for t in report["previews"] if t["mode"] == "keep")
        for item in (preview, keep):
            assert item["worst_path"][-1].endswith(":D") and item["setup_corner"] == report["timing_corners"][1]
            assert item["setup_ps"] > 0 and item["setup_violations"] == item["hold_violations"] == 0
        assert keep["physical_hit"] == warm and keep["proof"] == "proven-full"
        return keep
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
        views = item["timing_views"]
        assert [(v["check"], v["corner"], v["edge"]) for v in views] == [
            (check, corner, edge)
            for check, corner in (("setup", setup), ("setup", hold), ("hold", hold))
            for edge in ("rise", "fall")
        ]
        for view in views:
            slacks = view["slack_ps"]
            assert view["wns_ps"] == slacks[view["limiting_pin"]] == min(slacks.values())
            failing = [v for v in slacks.values() if v < 0]
            assert view["violations"] == len(failing) and abs(view["tns_ps"] - sum(failing)) < 1e-6
            assert view["comparisons"] >= len(slacks) and view["shortfalls"] <= view["comparisons"]
    trials = {t["mode"]: t for t in report["trials"]}
    assert trials["keep"]["reject"] == ["setup"] and not trials["bypass"]["reject"]
    assert trials["keep"]["setup_violations"] and trials["bypass"]["setup_violations"] == 0
    assert trials["bypass"]["worst_path"][-1] in trials["bypass"]["outputs"]
    for item in trials.values():
        assert item["physical_hit"] == warm and item["proof"] == "proven-full"
    audit = json.loads((path.parent / "bypass/route/clock_audit.json").read_text())
    assert not audit["borrowed_arcs"]
    assert audit["model_conflict"] is None
    return trials["bypass"], audit


driver = runpy.run_path("lhd/clock_fallback.py")


def check_timing():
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
    for damage in ("hold", "delay"):
        run(0.95, False, damage=damage)


def check_models():
    # Each failure must preserve this independent verified selection.
    run(0.90, False)
    for damage in ("gate", "table", "role", "flop", "logic"):
        run(0.95, False, damage=damage)


def check_late_data():
    # Prime the same workdir before changing the constraint and fast view.
    run(0.90, False)
    # A late external input receives less capture clock credit in the faster
    # view. Its setup path must agree in the audit and the final STA report.
    sdc.write_text(
        sdc.read_text().replace("advance d rst", "advance rst").replace(
            "1.95 [get_ports valid_in]", "0.3 [get_ports valid_in]\nset_input_delay -clock clk 1.8 [get_ports d]"
        )
    )
    late = run(0.95, False, late_data=True)
    repeat = run(0.95, True, late_data=True)
    for key in ("setup_ps", "setup_corner", "setup_edge", "worst_path", "hold_ps"):
        assert late[key] == repeat[key]

    timing = json.loads((selected / "timing.json").read_text())["designs"][0]
    audit = json.loads((selected / "route/clock_audit.json").read_text())
    worst = timing["setup_summary"]["worst_setup"]
    pin = next(p for p in audit["pins"] if p["pin"] == worst["endpoint"])
    assert min(pin["corners"][0][f"setup_{edge}_ps"] for edge in ("rise", "fall")) > late["setup_ps"]
    for fault in ("corner", "output", "hold", "tns", "duplicate"):
        stale, design = copy.deepcopy(audit), copy.deepcopy(timing)
        if fault == "corner":
            design["setup_summary"]["worst_setup"]["corner"] = late["corner_files"][0]
        elif fault == "output":
            del stale["outputs"][0]["corners"][1]["setup_fall_ps"]
        elif fault == "hold":
            design["endpoint_slacks"][0]["hold"] += 0.1
        elif fault == "tns":
            stale["domains"][0]["hold_tns_ps"] = -1
        else:
            design["endpoint_slacks"].append(design["endpoint_slacks"][0])
        try:
            trial = {}
            driver["audit_checks"](stale, trial)
            driver["check_setup_path"](stale, design["setup_summary"]["worst_setup"], trial)
            driver["check_propagation"](design, stale)
        except ValueError:
            continue
        raise AssertionError(f"accepted stale timing for {fault}")


def check_placement_cache():
    # Isolate the ungated fallback arm. Change the file in place, so the
    # command and source are identical and only the fast library differs.
    for late in ("false", "true"):
        options = settings + [
            "compile.clock.optional_gates=bypass", "synth.mapper=bsyn", "synth.backsynth.replay=off",
            "synth.backsynth.clock_priority=true", "synth.backsynth.predict_clock=true",
            "synth.clock.gate=false", "synth.clock.source_names=true", "synth.clock.report=true",
            "synth.clock.audit=true", "synth.clock.tree=true", "synth.clock.tree.balance=verified",
            "synth.clock.tree.gated_leaves=4", f"synth.clock.tree.after_gr={late}",
            "synth.place=true", "synth.place.legalize=true", "synth.place.virtual_buffers.after_gr=true", "synth.route=true",
        ]

        def synthesize(scale, fresh=False, warm=False):
            write_fast(scale)
            work = root / group / late / ("fresh" if fresh else "shared")
            result = root / "synth.json"
            cmd = [
                compiler, "synth", source, "--top", "top", "--workdir", work, "--stats", "--result-json", result,
                *[arg for value in options for arg in ("--set", value)],
            ]
            subprocess.run(cmd, cwd=root, check=True)
            data = json.loads(result.read_text())
            place = data["qor"]["place"]
            assert place["incremental"]["hit"] == warm and "pass.place.seed" not in data["recipe"]
            assert place["route"]["complete"]
            route = work / "synth/route"
            audit = json.loads((route / "clock_audit.json").read_text())
            return (
                place["gp_iterations"], place["initial_hpwl_um"], audit["setup_wns_ps"],
                audit["domains"][0]["hold_wns_ps"], (route / "routed.def").read_bytes(),
            )

        cold = synthesize(0.95)
        changed = synthesize(0.90)
        assert changed[3] != cold[3]
        fresh = synthesize(0.90, fresh=True)
        assert changed == fresh, (late, changed[:4], fresh[:4])
        restored = synthesize(0.95)
        assert cold == restored, (late, cold[:4], restored[:4])
        warm = synthesize(0.95, warm=True)
        assert cold == warm, (late, cold[:4], warm[:4])


checks = {"timing": check_timing, "models": check_models, "data": check_late_data, "cache": check_placement_cache}
for group in sys.argv[1:] or checks:
    selected = root / group / "clock_fallback/selected"
    checks[group]()
