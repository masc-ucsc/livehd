#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check the selected leaf against every routed clock, including cache invalidation at constant population."""

import json
import os
import re
import runpy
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
source.write_text("""pub mod top(advance:Bool, clk:Clock, d:U17, rst:Reset, valid_in:Bool) -> (q:U17@[]) {
  reg payload:U17:[clock_pin=clk, reset_pin=rst] = 0
  if advance and valid_in { payload = d }
  q = payload
}
""")
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 2.5 [get_ports clk]\n"
    "set_input_delay -clock clk 0.55 [get_ports {advance d rst}]\n"
    "set_input_delay -clock clk 2.45 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)
options = [
    f"synth.liberty={lib}",
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.route.hold_max_area_frac=0.80",
    "synth.clock.tree.after_gr=true",
    "synth.clock.tree.skew_period_fraction=0.20",
]


def check_branches(folder, expected):
    # Independently follow each Sky130HD clock through the DEF nets. The
    # audit follows the timing graph, which must name the same drivers.
    wires = {}
    design = (folder / "route/routed.def").read_text()
    for line in design.split("\nNETS ")[1].split("END NETS")[0].splitlines():
        if not line.startswith("- "):
            continue
        pins = re.findall(r"\( (\S+) (\S+) \)", line.split("+")[0])
        for pin in pins:
            assert pin not in wires, pin
            wires[pin] = pins
    pins = json.loads((folder / "route/clock_audit.json").read_text())["pins"]
    checked = set()
    for pin in pins:
        if not pin["clock_pin"] or pin["gate"]:
            continue
        bit, port = pin["pin"].split(":")
        sink = (bit, port)
        gated = 0
        for label in pin["clock_drivers"]:
            if label == "clk":
                assert ("PIN", "clk") in wires[sink]
                break
            instance, output = label.split(":")
            assert (instance, output) in wires[sink]
            if output == "GCLK":
                gated += 1
                sink = (instance, "CLK")
            else:
                assert output in ("X", "Y")
                sink = (instance, "A")
        else:
            raise AssertionError(pin)
        assert gated == int(bit not in expected), pin
        checked.add(bit)
    assert checked == {f"payload[{bit}]" for bit in range(17)}


for iteration in range(3):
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
            "--far-leaf",
            *[item for option in options for item in ("--set", option)],
        ],
        cwd=root,
        check=False,
        capture_output=True,
        text=True,
    )
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    trials = {t["mode"]: t for t in report["trials"]}
    assert proc.returncode == 0 and report["selected"] == "parent", (
        proc.stderr,
        report,
    )
    assert list(trials) == ["keep", "short", "parent", "ungated"]
    assert all(t["proof"] == "proven-full" and t["physical_hit"] == bool(iteration) for t in trials.values())
    assert all("setup" in trials[m]["reject"] for m in ("keep", "short", "ungated"))
    parent = trials["parent"]
    assert not parent["reject"] and parent["hold_ps"] >= 10 and parent["setup_ps"] >= 0
    chosen = report["far_leaf"]
    bits = chosen["bits"]
    assert bits and len(bits) < 17 and bits == parent["parent_bits"]
    baseline = trials["keep"]
    assert sorted(b for b, chain in baseline["clock_drivers"].items() if chain[0].split(":")[0] == chosen["driver"]) == bits
    assert parent["restored_checks"] == {baseline["control"]: [b + ":D" for b in bits]}
    check_branches(path.parent / "parent", bits)
    snapshot = tuple(parent["sha256"][f"route/{name}"] for name in ("routed.def", "clock_audit.json"))
    if not iteration:
        cold = snapshot
    else:
        assert cold == snapshot

# Reuse exactly the winning arm's workdir, changing one member of the leaf.
# Check that the former mapped graph, clock audit, and proof cannot stand in for the new ones.
folder = path.parent / "parent"
command = json.loads((folder / "synth.argv.json").read_text())
index = command.index("synth.clock.parent_bits=" + ",".join(bits))
replacement = [
    *bits[1:],
    next(b for b in sorted(baseline["clock_drivers"]) if b not in bits),
]
# Swapping two labels leaves aggregate coverage unchanged. The audit must
# reject that mismatch even before we rebuild the revised graph.
audit_bank = runpy.run_path("lhd/clock_fallback.py")["audit_bank"]
try:
    audit_bank(folder, json.loads((folder / "synth.json").read_text())["qor"], {"parent_bits": replacement})
except ValueError as error:
    assert "wrong clock branch" in str(error), error
else:
    raise AssertionError("accepted a different leaf with the same number of flops")

scratch = path.parent / "changed"
scratch.mkdir()
result = scratch / "synth.json"
command[command.index("--result-json") + 1] = str(result)
command[index] = "synth.clock.parent_bits=" + ",".join(replacement)
subprocess.run(command, cwd=scratch, check=True, capture_output=True)
assert not json.loads(result.read_text())["qor"]["place"]["incremental"]["hit"]
check_branches(root / "clock_fallback/work/parent/synth/synth", replacement)
proof = json.loads((folder / "proof.argv.json").read_text())
proof[proof.index("--result-json") + 1] = str(scratch / "proof.json")
subprocess.run(proof, cwd=scratch, check=True, capture_output=True)
lec = json.loads((scratch / "proof.json").read_text())["lec"]
assert lec["verdict"] == "proven-full" and not lec["bounded"]
for mask in (
    "payload[17]",
    "payload[01]",
    "wrong[0]",
    "payload[0],",
    "payload[0],payload[0]",
    ",".join(sorted(baseline["clock_drivers"])[:14]),
):
    command[index] = "synth.clock.parent_bits=" + mask
    proc = subprocess.run(command, cwd=scratch, check=False, capture_output=True)
    assert proc.returncode > 0 and "synth.clock.parent_bits" in json.loads(result.read_text())["error"]["message"], mask
check_branches(root / "clock_fallback/selected", bits)
