#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A late bus bit belongs on D in only one call of the shared bank."""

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
source = root / "banks.prp"
source.write_text("""pub mod bank(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {
  reg payload:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and valid_in { payload = d }
  q = payload
}

pub mod top(a0:Bool, a1:Bool, clk:Clock, d0:U8, d1:U8, rst:Reset, valid:U2) -> (q0:U8@[], q1:U8@[]) {
  const left = bank(advance=a0, clk=clk, d=d0, rst=rst, valid_in=(valid#[0] != 0))
  const right = bank(advance=a1, clk=clk, d=d1, rst=rst, valid_in=(valid#[1] != 0))
  q0 = left.q
  q1 = right.q
}
""")

preview = sys.argv[1:] == ["preview"]
bit = 0 if preview else 1
late, early = f"valid[{bit}]", f"valid[{1 - bit}]"
banks = ["left", "right"]
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 2.5 [get_ports clk]\n"
    f"set_input_delay -clock clk 0.55 [get_ports {{a0 a1 d0 d1 rst {early}}}]\n"
    f"set_input_delay -clock clk 2.45 [get_ports {{{late}}}]\n"
    "set_output_delay -clock clk 0.1 [all_outputs]\n"
)
settings = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    "synth.backsynth.virtual_buffers=true",  # the layouts do not follow how the mapper builds trees
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.utilization=0.60",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    f"synth.clock.tree.after_gr={str(not preview).lower()}",
    "synth.backsynth.replay=off",
]
cmd = [compiler, "synth", "clock-fallback", source, "--top", "top", "--workdir", root]
cmd += ["--set", "synth.clock.fallback.plan_first=true", "--set", "synth.clock.fallback.pass_limit=5"] if preview else ["--set", "synth.clock.fallback.pass_limit=2"]
cmd.extend(item for option in settings for item in ("--set", option))
for warm in (False, True):
    proc = subprocess.run(cmd, cwd=root, text=True, capture_output=True, check=False)
    assert proc.returncode == 0, (proc.stdout, proc.stderr)
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    assert report["selected"] == "short" and (root / "clock_fallback/selected").resolve() == path.parent / "short"
    keep, short = report["trials"]
    assert keep["worst_path"][0] == late and keep["worst_path"][-1] in keep["gate_members"]
    assert short["late"] == late and short["setup_ps"] > keep["setup_ps"] and short["hold_ps"] >= 10
    assert short["late_loads"] == [f"{banks[bit]}.payload[{i}]:D" for i in range(8)]
    assert len(short["source_bits"]) == 16
    if preview:
        forecast = next(t for t in report["previews"] if t["mode"] == "short")
        assert forecast["late"] == late and forecast["late_loads"] == short["late_loads"]
    for trial in (keep, short):
        assert trial["proof"] == "proven-full" and trial["physical_hit"] == warm
        assert trial["route_verify"] == {"complete": True, "open_nets": 0, "unrouted": 0, "violations": {}}

    # Follow the other bus lane in the routed implementation. Its only
    # endpoint is the gate serving the other call, even after cache reuse.
    folder = path.parent / "short"
    nets, _ = checks["def_connections"]((folder / "route/routed.def").read_text())
    (design,) = json.loads((folder / "timing.json").read_text())["designs"]
    (gate,) = checks["control_loads"](nets, design, short["clock_drivers"], set(short["gate_members"]), early)
    assert set(short["gate_members"][gate]) == {f"{banks[1 - bit]}.payload[{i}]" for i in range(8)}
