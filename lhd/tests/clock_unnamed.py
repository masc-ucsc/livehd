#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Track both calls of one anonymous register through merging, bit restoration and mapped induction."""

import json
import os
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import seq_library

root = Path(os.environ["TEST_TMPDIR"]).resolve()
compiler = Path("lhd/lhd").resolve()
checks = runpy.run_path("lhd/clock_fallback.py")
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
generator = Path("lhd/tests/clock_unnamed_graph").resolve()
name, node = subprocess.check_output([generator, root / "ref"], text=True).split()
assert subprocess.check_output([generator, root / "bad", "--drop-hold"], text=True).split() == [name, node]
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 3 [get_ports clk]\n"
    "set_input_delay -clock clk 0.55 [get_ports {advance d rst}]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)


def run(stage, *args, fail=False):
    result = root / (stage + ".json")
    cmd = [compiler, *args, "--workdir", root / stage, "--result-json", result]
    p = subprocess.run(cmd, cwd=root, text=True, capture_output=True, check=False)
    assert p.returncode > 0 if fail else p.returncode == 0, (p.stdout, p.stderr, result.read_text())
    return json.loads(result.read_text())


run("models_work", "pass", "liberty", "gensim", "--set", f"synth.liberty={lib}", "--emit-dir", "lg:models")
settings = [
    "mapper=bsyn",
    "clock.report=true",
    "clock.audit=true",
    "clock.tree=true",
    "clock.tree.balance=verified",
    "clock.tree.gated_leaves=4",
    "clock.gate_min_bits=4",
    "clock.tree.leaf_pull=1",
    "clock.source_names=true",
    "place.virtual_buffers.after_gr=true",
    "backsynth.clock_priority=true",
    "backsynth.predict_clock=true",
    "place=true",
    "place.legalize=true",
    "route=true",
    f"liberty={lib}",
    f"lef={tech},{lef}",
    "rcx_rules=",
    f"sdc={sdc}",
    "covers=false",
    "place.iterations=80",
    "place.grid.density=8",
    "place.pcrs.reset_pipeline=false",
    "dr.hold_max_area_frac=0.80",
    "backsynth.replay=off",
    "place.area_restarts=0",
]


def prove(ref, fail=False, effort="proof"):
    return run(
        "proof",
        "lec",
        "--ref",
        "lg:" + ref,
        "--impl",
        "lg:net",
        "--lib",
        "lg:models",
        "--top",
        "top",
        *(["--set", "formal.effort=" + effort] if effort else []),
        "--set",
        "formal.lec.synth_flop_names=true",
        "--set",
        "formal.simfail_run=false",
        fail=fail,
    )


def synthesize(*changes):
    opts = [*settings, *changes]
    return run(
        "build",
        "synth",
        "lg:ref",
        "--top",
        "top",
        "--stats",
        "--emit-dir",
        "lg:net",
        *(arg for option in opts for arg in ("--set", "synth." + option)),
    )["qor"]


def routed(qor, restored):
    trial = {"parent_bits": restored}
    folder = root / "build/synth"
    plan = folder / "pcrs_clock.json"
    if not plan.exists():
        plan.symlink_to("place/pcrs_clock.json")
    checks["audit_bank"](folder, qor, trial, allow_copies=True)
    return trial


# Neither unchanged control goes through the private parent-bit split.
# Both still need the same two source occurrences in every mapped bank.
for enable in (True, False):
    qor = synthesize(f"clock.gate={str(enable).lower()}", "merge_registers=false")
    trial = routed(qor, [])
    assert set(trial["clock_drivers"]) == {f"{call}.{name}[{i}]" for call in ("left", "right") for i in range(8)}
    assert sum(map(len, trial["gate_members"].values())) == (16 if enable else 0)
    checks["full_proof"](prove("ref"))


for merge, selected in [(True, "right"), (False, "right"), (False, "left")]:
    requested = ",".join(f"{selected}.{name}[{i}]" for i in (0, 1))
    for warm in (False, True):
        qor = synthesize("clock.gate=true", f"merge_registers={str(merge).lower()}", f"clock.parent_bits={requested}")
        assert qor["place"]["incremental"]["hit"] == warm
        rows = qor["clock_sources"]
        assert len(rows) == (8 if merge else 16)
        origins = set()
        for row in rows:
            assert row["stage"] == 0 and len(row.get("aliases", [])) == int(merge)
            for src in (row, *row.get("aliases", [])):
                assert src["anonymous"] and src["definition"] == "bank" and src["node"] == int(node)
                assert src["register"] == src["scope"] + name
                origins.add((src["scope"], row["bit"]))
        assert origins == {(scope, i) for scope in ("left.", "right.") for i in range(8)}

        # A merged alias selects the survivor's clock. With distinct storage
        # only the requested call may have two lanes on the parent.
        survivor = rows[0]["register"] if merge else selected + "." + name
        restored = [f"{survivor}[{i}]" for i in (0, 1)]
        trial = routed(qor, restored)
        assert {bit for bit, source in trial["source_bits"].items() if source["physical_control"] is None} == set(restored)
        proof = prove("ref")
        checks["full_proof"](proof)
        assert "pass.lec synth_flop_names:1" in proof["recipe"]
        assert ("cache:1" in proof["recipe"][-1]) == warm

    if merge:
        # Generated names need a proof engine. Reject an explicit sampled
        # run and use the standard proof fallback for an unspecified effort.
        refusal = prove("ref", fail=True, effort="test")
        assert "formal.lec.synth_flop_names requires" in refusal["error"]["message"]
        checks["full_proof"](prove("ref", effort=None))
        # Same anonymous ID and names, same workdir, different required hold.
        assert prove("bad", fail=True)["lec"]["verdict"] == "refuted-cex"
        rows[0]["aliases"][0]["node"] += 1
        try:
            checks["bind_source_bits"](qor, trial)
        except ValueError as error:
            assert "wrong unnamed source occurrence" in str(error)
        else:
            raise AssertionError("accepted an alias from a different source node")
