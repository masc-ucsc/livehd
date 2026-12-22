#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Restoring a branch of equal source words must keep a single bank of physical flops."""

import copy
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
source = root / "banks.prp"
# Keep the two source words in one synthesis group even after their data diverges.
source.write_text("""pub mod top::[synth.color="bank"](advance:Bool, clk:Clock, d:U16, rst:Reset, valid_in:Bool) -> (q0:U16@[], q1:U16@[]) {
  reg first:U16:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  reg second:U16:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and valid_in {
    first = d
    second = d
  }
  q0 = first
  q1 = second
}
""")
sdc = root / "signals.sdc"
late_reset = "--late-reset" in sys.argv
reset_delay = (
    "set_input_delay -clock clk 0.55 [get_ports {advance d}]\n"
    "set_input_delay -clock clk 0.75 [get_ports rst]\n"
    if late_reset
    else "set_input_delay -clock clk 0.55 [get_ports {advance d rst}]\n"
)
sdc.write_text(
    "create_clock -name clk -period 2.5 [get_ports clk]\n"
    f"{reset_delay}"
    "set_input_delay -clock clk 2.405 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)
early = "--early" in sys.argv
settings = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    # Keep the mapped bank fixed while testing physical branch restoration.
    "pass.backsynth.topology=xag",
    *CLOCK_PLACEMENT,
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=100",
    "synth.place.grid.density=8" if early or late_reset else "synth.place.grid.density=7",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.clock.tree.after_gr=false" if early else "synth.clock.tree.after_gr=true",
    "synth.clock.tree.skew_period_fraction=0.20",
]


def search():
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
        *[arg for opt in settings for arg in ("--set", opt)],
    ]
    proc = subprocess.run(cmd, cwd=root, text=True, capture_output=True, check=False)
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    assert proc.returncode == (0 if report["selected"] else 1), proc.stderr
    trials = {t["mode"]: t for t in report["trials"]}
    return path, report, trials


def run(warm):
    path, report, trials = search()
    assert report["selected"] == "parent"
    parent = trials["parent"]
    assert parent["proof"] == "proven-full" and parent["physical_hit"] == warm
    assert not parent["reject"], parent["reject"]
    assert len(parent["clock_drivers"]) == len(trials["keep"]["clock_drivers"]) == 16
    assert parent["source_bits"].keys() == parent["clock_drivers"].keys()
    restored = set(parent["parent_bits"])
    assert 0 < len(restored) < 16
    origins = set()
    for bit, row in parent["source_bits"].items():
        assert row["width"] == 16 and row["stage"] == 0
        (alias,) = row["aliases"]
        assert {row["register"], alias["register"]} == {"first", "second"}
        assert bit == f"{row['register']}[{row['bit']}]"
        assert (bit in restored) == row["restored"] == (row["physical_control"] is None)
        for r in (row, alias):
            assert r["definition"] == "banks.top" and not r["scope"]
            origins.add((r["node"], row["bit"]))
    assert len(origins) == 32
    return parent, path.parent / "parent"


cold, _ = run(False)
warm, folder = run(True)
published = root / "clock_fallback" / "selected"
assert published.resolve(strict=True) == folder
assert cold["source_bits"] == warm["source_bits"]
assert cold["sha256"]["route/routed.def"] == warm["sha256"]["route/routed.def"]
qor = json.loads((folder / "synth.json").read_text())["qor"]
audit = runpy.run_path("lhd/clock_fallback.py")["audit_bank"]

# Corrupt one lane's origin while preserving the physical sink count.
for defect, message in (
    ("duplicate", "duplicate source bit"),
    ("drop", "incomplete merge"),
    ("rename", "inconsistent source group"),
):
    stale = copy.deepcopy(qor)
    row = stale["clock_sources"][1]
    if defect == "duplicate":
        row["aliases"][0]["node"] = row["node"]
    elif defect == "drop":
        del row["aliases"]
    else:
        row["aliases"][0]["register"] = "unrelated"
    try:
        audit(folder, stale, {"parent_bits": warm["parent_bits"]}, allow_copies=True)
    except ValueError as error:
        assert message in str(error), error
    else:
        raise AssertionError(defect)

# Either source name selects the same physical bits. Turning register
# merging off keeps the other source on its original clock.
cmd = json.loads((folder / "synth.argv.json").read_text())
index = next(
    i for i, arg in enumerate(cmd) if arg.startswith("synth.clock.parent_bits=")
)
alias = qor["clock_sources"][0]["aliases"][0]["register"]
cmd[index] = f"synth.clock.parent_bits={alias}[0],{alias}[3]"
scratch = root / "alias"
scratch.mkdir()
result = scratch / "result.json"
cmd[cmd.index("--workdir") + 1] = str(scratch / "work")
cmd[cmd.index("--result-json") + 1] = str(result)
for merge in ("true", "false"):
    subprocess.run(
        [*cmd, "--set", f"synth.merge_registers={merge}"], cwd=scratch, check=True
    )
    data = json.loads(result.read_text())["qor"]
    assert not data["place"]["incremental"]["hit"]
    rows = data["clock_sources"]
    assert {r["bit"] for r in rows if r["restored"]} == {0, 3}
    if merge == "true":
        assert len(rows) == 16 and all(
            r["aliases"][0]["register"] == alias for r in rows
        )
    else:
        assert len(rows) == 32 and all("aliases" not in r for r in rows)
        assert {r["register"] for r in rows if r["restored"]} == {alias}

# A pair of names for the same physical bit must not consume two slots
# in the request. The same mask is legal with distinct storage.
cmd[index] = "synth.clock.parent_bits=first[0],second[0]"
proc = subprocess.run(cmd, cwd=scratch, capture_output=True, check=False)
assert proc.returncode > 0
assert "distinct physical bits" in json.loads(result.read_text())["error"]["message"]
subprocess.run([*cmd, "--set", "synth.merge_registers=false"], cwd=scratch, check=True)
rows = json.loads(result.read_text())["qor"]["clock_sources"]
assert {(r["register"], r["bit"]) for r in rows if r["restored"]} == {
    ("first", 0),
    ("second", 0),
}

# Reuse the placement hint across an enable edit and a die resize. One
# differing data bit prevents merging. The far leaf now spans both words.
original = source.read_text()
source.write_text(original.replace("and valid_in", "and !valid_in"))
# The inverted enable alone can still close timing. Move its arrival
# 60 ps later to exercise rejection without replacing the published bank.
original_sdc = sdc.read_text()
sdc.write_text(original_sdc.replace("2.405", "2.465"))
_, rejected, inverted = search()
sdc.write_text(original_sdc)
assert rejected["selected"] is None
assert published.resolve(strict=True) == folder
assert "setup" in inverted["parent"]["reject"]
assert all(
    t["proof"] == "proven-full" and not t["physical_hit"] for t in inverted.values()
)
source.write_text(original.replace("second = d", "second = d ^ 1"))
for warm_hit in (False, True):
    path, changed, trials = search()
    parent = trials["parent"]
    assert trials["keep"]["setup_ps"] < 0
    if early:
        assert changed["selected"] is None and "hold" in parent["reject"]
        assert parent["hold_ps"] < changed["hold_ps"]
    elif not late_reset and parent["hold_ps"] < changed["hold_ps"]:
        # The shared reset repair can cost more setup than the router permits.
        # Reject that layout and keep the last published result. The separate
        # late-reset case must close both checks on the same mixed-word leaf.
        assert parent["setup_ps"] > 0 and parent["reject"] == ["hold"], parent
        assert (
            trials["short"]["reject"] == ["hold"]
            and "setup" in trials["ungated"]["reject"]
        )
        assert changed["selected"] is None
    else:
        assert changed["selected"] == "parent" and not parent["reject"]
        assert parent["setup_ps"] > 0 and parent["hold_ps"] >= changed["hold_ps"]
    assert published.resolve(strict=True) == (
        path.parent / "parent" if changed["selected"] else folder
    )
    if not warm_hit:
        cold_choice = (
            changed["selected"],
            parent["reject"],
            parent["sha256"]["route/routed.def"],
        )
    else:
        assert cold_choice == (
            changed["selected"],
            parent["reject"],
            parent["sha256"]["route/routed.def"],
        )
    assert len(parent["source_bits"]) == 32
    assert all("aliases" not in row for row in parent["source_bits"].values())
    assert {bit.split("[")[0] for bit in parent["parent_bits"]} == {"first", "second"}
    assert set(parent["parent_bits"]) == set(changed["far_leaf"]["bits"])
    for mode, trial in trials.items():
        assert trial["physical_hit"] == warm_hit and trial["proof"] == "proven-full"
        proof = json.loads((path.parent / mode / "proof.json").read_text())
        assert ("cache:1" in proof["recipe"][-1]) == warm_hit
        assert not trial["loop_nets"] and not trial["estimated_nets"]
