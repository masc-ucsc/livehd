#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare early PCRS topologies with identical legal storage and port locations."""

import copy
import json
import os
import re
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from clock_fixture import fastest_legal, library, placement

root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
placing = sys.argv[1:] in ([], ["placement"])
# The strong buffer makes a private gate copy worth its area. The renamed and
# arrival cases need outputs that the flops drive without a buffer.
lib, tech, lef = library(root, "BUF_X4", "CG_X2") if placing else library(root)
source = root / "fill_payload.prp"
source_text = """pub mod top(advance:Bool, clk:Clock, d:U26, rst:Reset, valid_in:Bool) -> (q:U26@[]) {
  reg payload:U26:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and valid_in { payload = d }
  q = payload
}
"""
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 0.3 [get_ports clk]\n"
    # Early enough that the buffered bank needs hold buffers.
    "set_input_delay -clock clk 0.058 [get_ports {advance d rst}]\n"
    # A private copy costs the enable about 9 ps, which its bank must have to spare.
    f"set_input_delay -clock clk {0.2592 if placing else 0.261} [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.01 [all_outputs]\n"
)
options = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    "synth.timing.local_sizing=false",  # Hold data sizing fixed while changing the clock banks.
    # The placement case measures the two private copies on a fixed data path and layout.
    *(["pass.bsyn.topology=mixed", "synth.fanout.deadline=false", "synth.place.cell_repulsion.weight=1"] if placing else []),
    # The trials below depend on the cells a timing-first search leaves: no slack is traded for area once setup is met.
    "synth.backsynth.delay_exponent=inf",
    # With few loads a gate, the enable of the ungated bank needs one more level
    # than those of the smaller banks, so that bank misses setup.
    *placement(9 if placing else 24 if sys.argv[1:] == ["arrival"] else 16),
    "synth.backsynth.calls=10",  # a short search: the winners below depend on single cells
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.dr.hold_target_percent=10",  # more than the winner has: its hold buffers are part of the check
    "synth.clock.tree.skew_period_fraction=0.20",
]


def run(*args, failure=False, iterations=55):
    cmd = [
        compiler,
        "synth",
        "clock-fallback",
        source,
        "--top",
        "top",
        "--workdir",
        root,
        "--set", "synth.clock.fallback.far_leaf=true",
        "--set",
        f"synth.place.iterations={iterations}",
        *[item for setting in options for item in ("--set", setting)],
        *args,
    ]
    proc = subprocess.run(cmd, cwd=root, text=True, capture_output=True, check=False)
    report = Path(proc.stdout.strip())
    data = json.loads(report.read_text())
    assert (proc.returncode != 0) == failure, (proc.stderr, data)
    return report.parent, data


def locations(path, fixed):
    text = path.read_text()
    cells = dict(re.findall(r"^- (payload\[\d+\]) (.*) ;$", text, re.MULTILINE))
    ports = dict(re.findall(r"^- (\S+) \+ NET \S+ (.*) ;$", text.split("END COMPONENTS")[1].split("END PINS")[0], re.MULTILINE))
    assert len(cells) == 26 and len(ports) == 56
    result = {}
    for name, pose in {**cells, **ports}.items():
        assert not fixed or "+ FIXED (" in pose, name
        result[name] = pose.replace("+ PLACED (", "+ FIXED (")
    return result


selected = root / "clock_fallback/selected"


def check_placement():
    source.write_text(source_text.replace("pub mod top(", 'pub mod top::[synth.color="bank"]('))
    free, report = run("--set", "synth.backsynth.replay=off")
    assert "fixed_flops" not in report
    seed = free / "keep"
    reference = locations(seed / "route/routed.def", False)
    assert locations(free / "parent/route/routed.def", False) != reference
    opts = ["--set", f"synth.clock.fallback.fixed_flops={seed}", "--set", "synth.clock.tree.gate_copies=2"]
    cold = None
    for repeat in range(3):
        folder, result = run(*opts)
        assert result["selected"] == fastest_legal(result) and result["fixed_flops"]["count"] == 26
        assert locations(folder / "fixed.def", True) == reference
        assert result["settings"]["synth.backsynth.replay"] == "off"
        trials = {t["mode"]: t for t in result["trials"]}
        assert len(trials) == 8 and len(trials["parent"]["gate_members"]) == 2
        assert len(trials["parent_copies"]["gate_members"]) == 3
        assert trials["parent_copies"]["parent_bits"] == trials["parent"]["parent_bits"]
        assert not trials["parent"]["reject"] and not trials["parent_copies"]["reject"]
        assert trials["ungated"]["reject"] == ["setup"]
        snapshot = []
        for mode, t in trials.items():
            assert t["proof"] == "proven-full" and t["physical_hit"] == bool(repeat), t
            assert t["fixed_frame_sha256"] == result["fixed_flops"]["sha256"]
            for name in ("placed.def", "route/routed.def"):
                assert locations(folder / mode / name, True) == reference
            rc = json.loads((folder / mode / "synth.json").read_text())["qor"]["place"]["route"]
            delivered = (folder / mode / "route/routed.def").read_text()
            assert rc["rc_extracted_nets"] == int(re.search(r"^NETS (\d+) ;", delivered, re.MULTILINE)[1])
            if mode == "buffered":
                assert "__pcrs_hold_" in delivered
            snapshot.append((t["gate_members"], t["setup_ps"], t["hold_ps"], t["sha256"]["route/routed.def"]))
        if repeat:
            assert snapshot == cold
        else:
            cold = snapshot

    # Time only a complete extraction. A real loop cut in either the
    # incumbent or its replacement still blocks the comparison.
    driver = runpy.run_path("lhd/clock_fallback.py")
    bank = folder / "buffered"
    qor = json.loads((bank / "synth.json").read_text())["qor"]
    ref = {"mode": "buffered", "reject": []}
    arrivals = driver["audit_bank"](bank, qor, ref, True)
    # In a free placement the single gate may move even when its flop
    # arrival times do not. Exercise all four edges of the clock check.
    single = dict(ref, mode="keep")
    (gate,) = single["gate_arrivals"]
    for corner, edges in single["gate_arrivals"][gate].items():
        for edge in edges:
            moved = copy.deepcopy(single)
            moved["gate_arrivals"][gate][corner][edge] += 151
            driver["qualify"](moved, arrivals, single, arrivals, 0.05, "10")
            assert moved["reject"] == ["arrival"]
            assert moved["shift_at"] == (gate, corner, edge, gate)
            assert abs(moved["shift_ps"] - 151) < 1e-8
    for before, after, reason in ((1, 0, "reference_rc_loop_nets"), (0, 1, "rc_loop_nets")):
        candidate = dict(ref, loop_nets=after, reject=[])
        driver["qualify"](candidate, arrivals, dict(ref, loop_nets=before), arrivals, 0.2, "10")
        assert candidate["reject"] == [reason]
    qor["place"]["route"]["rc_extracted_nets"] -= 1
    try:
        driver["audit_bank"](bank, qor, {}, True)
    except ValueError as exc:
        assert "incomplete routed RC coverage" in str(exc)
    else:
        raise AssertionError("accepted stale extraction counts")

    # Omitting a sink from the seed audit must not qualify a partial placement.
    # Keep the published winner even though the trial itself proved equivalent.
    saved = selected.resolve()
    bad = root / "partial"
    (bad / "route").mkdir(parents=True)
    (bad / "route/routed.def").symlink_to(seed / "route/routed.def")
    audit = json.loads((seed / "route/clock_audit.json").read_text())
    audit["pins"] = [p for p in audit["pins"] if p["pin"] != "payload[0]:K"]
    (bad / "route/clock_audit.json").write_text(json.dumps(audit))
    _, result = run("--set", f"synth.clock.fallback.fixed_flops={bad}", failure=True)
    assert result["selected"] is None and "changed fixed flop membership" in result["error"], result
    assert not result["trials"][0]["physical_hit"]
    assert selected.resolve() == saved


def check_renamed():
    # Isolate the buffered trial. Only the register name changes, and
    # the direct outputs identify all 16 positions in the original DEF.
    text = source_text.replace("U26", "U16")
    source.write_text(text)
    free, _ = run("--set", "synth.clock.fallback.pass_limit=1", "--set", "synth.backsynth.replay=off", iterations=70)
    seed = free / "keep"
    source.write_text(text.replace("payload", "renamed"))
    opts = ["--set", f"synth.clock.fallback.fixed_flops={seed}", "--set", "synth.clock.fallback.pass_limit=1"]
    folder, report = run(*opts, iterations=70)
    (trial,) = report["trials"]
    assert report["selected"] == "buffered" and trial["proof"] == "proven-full"
    assert trial["physical_aliases"] == {f"renamed[{i}]": f"payload[{i}]" for i in range(16)}
    assert trial["fixed_frame_sha256"] == report["fixed_flops"]["sha256"]
    assert trial["route_verify"] == {"complete": True, "open_nets": 0, "unrouted": 0, "violations": {}}

    # A changed output in the seed audit cannot override the routed DEF.
    audit = seed / "route/clock_audit.json"
    data = json.loads(audit.read_text())
    for net in data["signal_nets"]:
        if "PIN:q[1]" in net:
            net[net.index("PIN:q[1]")] = "PIN:q[0]"
    audit.write_text(json.dumps(data))
    _, rejected = run(*opts, iterations=70, failure=True)
    assert "wrong DEF connections" in rejected["error"] and not rejected["trials"]
    assert selected.resolve() == folder / "buffered"


def check_arrival():
    # An acceptable predicted shift can exceed the routed bound. The
    # unpartitioned clock must remain available for this first copy too.
    source.write_text(source_text.replace("U26", "U16"))
    # Free placement moves the flops enough to change this decision across
    # build modes. Replay the same 16-bit parent trial at both periods.
    options.append("synth.clock.tree.gate_copies=2")
    original = sdc.read_text()
    seed = root / "arrival"
    route = seed / "route"
    route.mkdir(parents=True)
    frame = Path("lhd/tests/clock_fixed_arrival.def").resolve()
    (route / "routed.def").symlink_to(frame)
    pins = [{"pin": f"payload[{bit}]:K", "clock_pin": True, "gate": False} for bit in range(16)]
    (route / "clock_audit.json").write_text(json.dumps({"pins": pins, "unclocked_flops": []}))
    options.remove("synth.clock.tree.skew_period_fraction=0.20")
    options.append("synth.clock.tree.skew_period_fraction=0.05")
    # At the first period the second gate shifts the clock by 17.1 ps where 15.2 ps
    # were planned, and the bound is 16 ps. At the second period it shifts it by
    # 15.3 ps, and the bound is 17.75 ps.
    for period, allowed, shift in ((0.32, False, 17.1), (0.355, True, 15.3)):
        sdc.write_text(original.replace("period 0.3 ", f"period {period} "))
        # Only the two arms compared here: another one can be faster than both.
        folder, result = run("--set", f"synth.clock.fallback.fixed_flops={seed}", "--set", "synth.clock.fallback.pass_limit=2", iterations=70)
        assert (folder / "fixed.def").read_bytes() == frame.read_bytes()
        trials = {t["mode"]: t for t in result["trials"]}
        incumbent, candidate = trials["buffered"], trials["keep"]
        assert len(incumbent["gate_members"]) == 1 and len(candidate["gate_members"]) == 2
        assert incumbent["proof"] == candidate["proof"] == "proven-full"
        assert not incumbent["reject"] and candidate["setup_ps"] > incumbent["setup_ps"]
        assert abs(candidate["shift_ps"] - shift) < 0.5, candidate["shift_ps"]
        assert candidate["reject"] == ([] if allowed else ["arrival"])
        winner = result["selected"]
        assert winner == fastest_legal(result) and (winner == "keep") == allowed
        assert len(trials[winner]["gate_members"]) == (2 if allowed else 1)
        assert selected.resolve() == folder / winner


if __name__ == "__main__":
    checks = {"placement": check_placement, "arrival": check_arrival, "renamed": check_renamed}
    for case in sys.argv[1:] or checks:
        checks[case]()
