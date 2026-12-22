#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Keep a required late input on D and prove the routed hold in both configurations."""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import seq_library

root = Path(os.environ["TEST_TMPDIR"])
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
source = root / "fill_payload.prp"
source.write_text("""pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg payload:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and valid_in { payload = d }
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


def run(tag, work, *args):
    result = root / (tag + ".json")
    proc = subprocess.run(
        [compiler, *args, "--workdir", work, "--result-json", result], cwd=root, check=False, text=True, capture_output=True
    )
    assert proc.returncode == 0, (tag, proc.stdout[-1000:], proc.stderr[-1000:], result.read_text()[-1000:])
    if tag == "short":
        assert "kept 'valid_in' on the data enable of 8 register bit(s)" in proc.stderr, proc.stderr[-1200:]
    return json.loads(result.read_text())


def prove(tag, ref, impl):
    result = run(
        "lec_" + tag,
        "proof_" + tag,
        "lec",
        "--ref",
        "lg:" + ref,
        "--impl",
        impl,
        "--top",
        "fill_payload.top",
        "--lib",
        "lg:cells",
        "--set",
        "formal.effort=proof",
    )
    proof = result["lec"]
    assert proof["verdict"] == "proven-full" and not proof["bounded"], proof


run("models", "gensim", "pass", "liberty", "gensim", lib, "--emit-dir", "lg:cells")
run("reference", "ref", "compile", source.name, "--top", "top", "--emit-dir", "lg:ref_lg")
work = root / "physical"
options = [
    "synth.mapper=bsyn",
    "synth.covers=false",
    "synth.clock.report=true",
    "synth.clock.audit=true",
    "synth.clock.tree.gated_leaves=4",
    "synth.clock.tree.after_gr=false",
    "synth.place.virtual_buffers.after_gr=true",
    "synth.clock.tree.leaf_pull=1",
    "synth.backsynth.clock_priority=true",
    "synth.backsynth.predict_clock=true",
    "synth.clock.gate_min_bits=4",
    "synth.clock.gate=true",
    "synth.clock.tree=true",
    "synth.clock.tree.balance=verified",
    f"synth.liberty={lib}",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    "synth.place=true",
    "synth.route=true",
    "synth.place.legalize=true",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
]
for tag, shorten in (("shared", False), ("short", True), ("warm", True), ("repeat", True), ("restore", False)):
    flags = options + (["synth.clock.data_input=valid_in"] if shorten else [])
    impl = "lg:" + tag + "_graph"
    data = run(
        tag,
        work,
        "synth",
        source.name,
        "--top",
        "top",
        *[item for flag in flags for item in ("--set", flag)],
        "-d",
        "clock-data-input",
        "--stats",
        "--emit-dir",
        impl,
    )
    place = data["qor"]["place"]
    route = place["route"]
    assert route["complete"] and not (route["unrouted"] or route["findings"])
    if tag in ("short", "warm", "repeat"):
        assert place["incremental"]["hit"] == (tag != "short"), place["incremental"]
    path = (work / "synth/route/worst_path.txt").read_text().strip()
    design = (work / "synth/route/routed.def").read_bytes()
    assert path.startswith("valid_in -> "), path
    audit_path = work / "synth/route/clock_audit.json"
    audit = json.loads(audit_path.read_text())
    controls = [p for p in audit["pins"] if p["gate"] and not p["clock_pin"]]
    clocks = [p for p in audit["pins"] if p["clock_pin"]]
    assert len(clocks) == 9 and all(p["propagated"] for p in clocks), clocks
    assert len(controls) == 1 and controls[0]["complete"], controls
    assert audit["pulse_checks"] >= len(clocks) and not audit["missing_pulse_checks"], audit
    assert audit["hold_computed"] and not audit["pulse_violations"], audit
    assert not audit["incomplete_inputs"], audit
    for pin in audit["pins"]:
        if pin["clock_pin"] or pin["fixed"]:
            continue
        for check in ("setup", "hold"):
            slacks = [c[f"{check}_{t}_ps"] for c in pin["corners"] for t in ("rise", "fall") if f"{check}_{t}_ps" in c]
            assert slacks and None not in slacks and min(slacks) == pin[f"{check}_ps"], pin
    if shorten:
        assert re.search(r" -> payload\[\d+\]:D$", path), path
        if tag == "short":
            short = design
            short_audit = audit
        else:
            assert design == short and audit == short_audit
        audit_path.unlink()  # A hit must restore the actual generation.
    else:
        assert path.endswith(":GATE"), path
    prove(tag, "ref_lg", impl)

# Bare synthesis replay has an independent shortcut above the physical cache.
# It must detect both a different generation's report and a missing one.
run("record", work, "synth", source.name, "--top", "top", *[item for flag in options for item in ("--set", flag)], "--stats")
audit = json.loads(audit_path.read_text())
for tag in ("fresh", "stale", "missing", "repaired"):
    if tag == "stale":
        audit_path.write_text(json.dumps(short_audit))
    elif tag == "missing":
        audit_path.unlink()
    result = root / f"replay_{tag}.json"
    subprocess.run([compiler, "synth", "--result-json", result], cwd=work / "synth", check=True, capture_output=True)
    replay = json.loads(result.read_text())
    assert replay["recipe"][0].startswith("synth: up to date") == (tag in ("fresh", "repaired")), (tag, replay["recipe"])
    assert json.loads(audit_path.read_text()) == audit
