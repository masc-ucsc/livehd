#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Follow two accepted private copies through mapping, detailed routing and warm replay."""

import json
import os
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from clock_fixture import fastest_legal, library, placement

root = Path(os.environ["TEST_TMPDIR"])
compiler = Path("lhd/lhd").resolve()
# With a strong buffer, a private copy of the weak gate saves enough to pay for
# itself. With the small cells, two leaves get a gate each from the start.
strong = library(root, "BUF_X4", "CG_X2")
small = root / "small"
small.mkdir()
small = library(small)
source = root / "fill_payload.prp"
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 0.3 [get_ports clk]\n"
    "set_input_delay -clock clk 0.057 [get_ports {advance d rst}]\n"
    "set_input_delay -clock clk 0.245 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.01 [all_outputs]\n"
)
options = [
    "synth.rcx_rules=",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    "pass.bsyn.topology=mixed",  # Keep the gate placement used to qualify the two copy sites.
    # The trials below depend on the cells a timing-first search leaves: no slack is traded for area once setup is met.
    "synth.backsynth.delay_exponent=inf",
    *placement(),
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=50",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.clock.tree.skew_period_fraction=0.20",
]


def read(path):
    return json.loads(path.read_text())


def search(bits, copies, hit, late=False, winner="keep", cells=strong):
    # Keep the multi-copy donors in one synthesis group. The 14-bit case
    # exercises the natural partition and a copied worst-path endpoint.
    group = '::[synth.color="bank"]' if bits != 14 else ""
    text = f"""pub mod top{group}(advance:Bool, clk:Clock, d:U{bits}, rst:Reset, valid_in:Bool) -> (q:U{bits}@[]) {{
  reg payload:U{bits}:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and valid_in {{ payload = d }}
  q = payload
}}
"""
    source.write_text(text)
    lib, tech, lef = cells
    settings = [*options, f"synth.liberty={lib}", f"synth.lef={tech},{lef}", "synth.place.grid.density=8", f"synth.clock.tree.after_gr={str(late).lower()}"] + (
        [f"synth.clock.tree.gate_copies={copies}"] if copies else []
    )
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
            *[item for option in settings for item in ("--set", option)],
        ],
        cwd=root,
        capture_output=True,
        text=True,
        check=False,
    )
    path = Path(proc.stdout.strip())
    result = read(path)
    assert proc.returncode == 0, (proc.stderr, result)
    trials = {t["mode"]: t for t in result["trials"]}
    assert result["selected"] == fastest_legal(result) and not trials[winner]["reject"], result
    expected = {"keep", "short", "parent", "ungated"}
    if copies:
        expected.update({"keep_copies", "short_copies", "parent_copies"})
    assert set(trials) == expected, trials
    for trial in trials.values():
        assert trial["physical_hit"] == hit and trial["proof"] == "proven-full", trial
        assert "sha256" in trial, trial["reject"]
    return path.parent, trials


def check_partition(folder, trial, copies):
    members = trial["gate_members"]
    assert len(members) == 1 + copies
    assert set(trial["control_origin"]) == set(members)
    assert set(trial["control_origin"].values()) == {trial["control"]}
    tree = read(folder / "pcrs_clock.json")
    accepted = [p for p in tree["gate_partition_trials"] if p["decision"] == "accepted"]
    assert len(accepted) == copies and all(p["control_load_ff"] > 0 for p in accepted)
    assert len({p["copy"] for p in accepted}) == copies
    for part in accepted:
        assert part["gate"] + ":E" == trial["control"]
        assert part["copy"] + ":E" in members
    bits = [*trial.get("parent_bits", []), *(bit for branch in members.values() for bit in branch)]
    assert len(bits) == len(set(bits)) and set(bits) == set(trial["clock_drivers"])
    return accepted


if sys.argv[1:] == ["branches"]:
    # A copied pin can end the worst path. Charge its D replacements to that
    # branch, and keep the donor's original controls for the other half. Mapping
    # the restored muxes with their shared enable lets the parent arm win.
    folder, trials = search(14, None, False, winner="parent", cells=small)
    assert "pass.place.seed" not in read(folder / "keep/synth.json")["recipe"]
    keep = trials["keep"]
    (copy,) = check_partition(folder / "keep", keep, 1)
    pin = copy["copy"] + ":E"
    assert keep["worst_path"][-1] == pin != keep["control"]
    assert keep["gate_members"][pin] == trials["parent"]["parent_bits"]
    assert trials["parent"]["restored_checks"] == {pin: [b + ":D" for b in keep["gate_members"][pin]]}
    assert set(trials["ungated"]["restored_checks"]) == set(keep["gate_members"])


    # A second copy adds a jog to a clock wire. Its duplicate contact must not
    # count as a cut RC loop, so both routes qualify, and the first copy is faster.
    folder, trials = search(26, 2, False, late=True, winner="parent")
    assert not trials["parent_copies"]["reject"] and trials["parent_copies"]["loop_nets"] == 0
    assert trials["parent"]["setup_ps"] > trials["parent_copies"]["setup_ps"]
    assert (root / "clock_fallback/selected").resolve() == folder / fastest_legal({"trials": list(trials.values())})
    raise SystemExit(0)

# On the original 28-bit bank all copy sites violate the hold margin.
# Moving the far leaf back to D creates a 21-bit residual with two legal copies.
for i in range(3):
    folder, trials = search(28, 2, bool(i))
    keep_tree = read(folder / "keep_copies/pcrs_clock.json")
    rejected = keep_tree["gate_partition_trials"]
    assert len(rejected) == 4 and all(p["decision"] == "hold_margin" for p in rejected)
    assert len(trials["keep"]["gate_members"]) == 1
    parent = trials["parent_copies"]
    assert not parent["reject"] and parent["setup_ps"] < trials["keep"]["setup_ps"]
    sizes = [len(v) for v in parent["gate_members"].values()]  # seven registers a leaf, give or take one by placement
    assert len(parent["parent_bits"]) == 7 and sum(sizes) == 21 and all(6 <= n <= 8 for n in sizes), sizes
    accepted = check_partition(folder / "parent_copies", parent, 2)
    assert [p["direct_residual"] for p in accepted] == [False, True]
    snapshot = (parent["gate_members"], parent["sha256"]["route/routed.def"], parent["sha256"]["route/clock_audit.json"])
    if i == 0:
        cold = snapshot
    else:
        assert cold == snapshot

# A donor mismatch cannot be excused by correct counts or a successful proof.
fallback = runpy.run_path("lhd/clock_fallback.py")
audit_bank = fallback["audit_bank"]
bad = root / "bad"
bad.mkdir()
for name in ("route", "timing.json", "pcrs_clock_structure.json"):
    (bad / name).symlink_to(folder / "parent_copies" / name)
tree = read(folder / "parent_copies/pcrs_clock.json")
copy = next(n for n in tree["networks"] if "partitioned_from" in n)
copy["partitioned_from"] = "wrong"
(bad / "pcrs_clock.json").write_text(json.dumps(tree))
try:
    audit_bank(bad, read(folder / "parent_copies/synth.json")["qor"], {"parent_bits": parent["parent_bits"]}, True)
except ValueError as exc:
    assert "wrong PCRS donor" in str(exc), exc
else:
    raise AssertionError("accepted an unrelated gate")

# A stale tree can preserve all counts and the gate membership. Check
# branches against the routed paths even when there are no gate copies.
for mode in ("keep", "ungated"):
    source_dir = folder / mode
    stale = root / ("stale_" + mode)
    stale.mkdir()
    for item in ("route", "timing.json", "pcrs_clock_structure.json"):
        (stale / item).symlink_to(source_dir / item)
    qor = read(source_dir / "synth.json")["qor"]
    tree = read(source_dir / "pcrs_clock.json")
    network = next(n for n in tree["networks"] if (n["source_instance"] == "PIN") == (mode == "ungated"))
    leaves = [branch["children"] for branch in network["branches"] if branch["leaf"]]
    left, right = leaves[:2]
    left[0], right[0] = right[0], left[0]
    (stale / "pcrs_clock.json").write_text(json.dumps(tree))
    try:
        audit_bank(stale, qor, {}, True)
    except ValueError as error:
        assert "wrong PCRS clock driver" in str(error), error
    else:
        raise AssertionError(f"accepted crossed {mode} leaf sinks")

# A short between two leaf nets leaves every driver/sink pair connected.
# Exercise the DEF check alone with two buffers on one primary clock.
shorted = root / "shorted"
(shorted / "route").mkdir(parents=True)
pins = {"q0": "q0:CLK", "q1": "q1:CLK"}
drivers = {"q0": ["b0:X", "clk"], "q1": ["b1:X", "clk"]}
trunk = "- clk ( PIN clk ) ( b0 A ) ( b1 A ) ;"
leaves = "( b0 X ) ( q0 CLK )", "( b1 X ) ( q1 CLK )"
routed = shorted / "route/routed.def"
header = "VERSION 5.8 ;\nPINS 1 ;\n- clk + NET clk + DIRECTION INPUT ;\nEND PINS\n"
routed.write_text(f"{header}NETS 3 ;\n{trunk}\n- n0 {leaves[0]} ;\n- n1 {leaves[1]} ;\nEND NETS\n")
clock_audit = {"pins": [], "instances": [], "signal_nets": [["PIN:clk", "b0:A", "b1:A"], ["b0:X", "q0:CLK"], ["b1:X", "q1:CLK"]]}
fallback["routed_nets"](shorted, pins, drivers, clock_audit)
routed.write_text(f"{header}NETS 2 ;\n{trunk}\n- n0 {leaves[0]} {leaves[1]} ;\nEND NETS\n")
try:
    fallback["routed_nets"](shorted, pins, drivers, clock_audit)
except ValueError as error:
    assert "multiple DEF clock drivers" in str(error), error
else:
    raise AssertionError("accepted shorted clock branches")

# The default arm stays available without rebuilding the original placement.
folder, trials = search(28, None, True)
single = trials["parent"]
assert not check_partition(folder / "parent", single, 1)[0]["direct_residual"]
assert single["sha256"]["route/routed.def"] != cold[1]
