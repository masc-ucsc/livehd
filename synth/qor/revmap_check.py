# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Synthesize a reverse-mapped Pyrope fixture and compare its delay with its reference mapping.

Usage: revmap_check.py synth/qor/revmap/<case>.prp

<case>.v is a mapped netlist in lhdfake2n base cells, <case>.prp the same logic
in Pyrope and <case>.sdc the constraints. The check proves that the Pyrope
matches the netlist, times the netlist unchanged with synth.input_mapped, then
synthesizes the Pyrope for a clock as fast as that netlist, with the default flow
but no buffers in front of the output ports. Synthesis passes when its delay is
at most (1 + tolerance) times the reference. Its area is reported, not judged. Delay
is the clock period minus the worst setup slack, so port delays count.

Optional header tags in the leading /* ... */ comment of the .prp:
  :tolerance: 0.01     allowed relative excess of the delay (default 0.01)
  :top: top            top module (default top)
  :set: key=value      extra option for the Pyrope synthesis (repeatable)
"""

import json
import math
import os
import re
import subprocess
import sys
from pathlib import Path

prp = Path(sys.argv[1])
case = prp.stem
netlist = prp.with_suffix(".v")
sdc = prp.with_suffix(".sdc")
lib = Path("tech/lhdfake2n/base/cells.lib")
root = Path(os.environ.get("TEST_TMPDIR", "/tmp")) / case
root.mkdir(parents=True, exist_ok=True)

header = re.match(r"\s*/\*(.*?)\*/", prp.read_text(), re.S)
tags = re.findall(r"^\s*:(\w+):\s*(.*?)\s*$", header.group(1), re.M) if header else []
tolerance = float(next((v for k, v in tags if k == "tolerance"), "0.01"))
top = next((v for k, v in tags if k == "top"), "top")
extra = [arg for k, v in tags if k == "set" for arg in ("--set", v)]


def lhd(label, *args):
    report = root / f"{label}.json"
    proc = subprocess.run(["lhd/lhd", *map(str, args), "--workdir", root / label, "--result-json", report, "-q"],
                          capture_output=True, text=True)
    assert proc.returncode == 0, (label, proc.stderr[-1500:], report.read_text()[-1500:] if report.exists() else "")
    return json.loads(report.read_text())


def measure(label, source, constraints, *options):
    result = lhd(label, "synth", source, "--top", top, "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={constraints}",
                 "--emit", f"verilog:{root / label}.v", *options)
    design = result["qor"]["sta"]["designs"][0]
    period_ns = list(design["setup_summary"]["clock_periods_ps"].values())[0] / 1000.0
    delay = period_ns - design["wns"]
    return {"area": design["area"], "delay_ps": delay * 1000.0, "cells": design["cells"], "adp2": design["area"] * delay * delay}


lhd("cells", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells")
proof = lhd("fixture_lec", "lec", "--impl", f"verilog:{netlist}", "--ref", prp, "--top", top,
            "--lib", f"lg:{root}/cells", "--set", "formal.effort=proof")["lec"]
assert proof["verdict"] == "proven-full", (f"{prp} and {netlist} differ", proof)

ref = measure("reference", netlist, sdc, "--set", "compile.slang.liberty_cells=true", "--set", "synth.input_mapped=true")
# The period in the fixture goes stale: the timing of the netlist moves with the wire estimates.
clock = root / "clock.sdc"
text, clocks = re.subn(r"(create_clock[^\n]*-period\s+)[\d.]+", lambda m: f"{m[1]}{math.ceil(ref['delay_ps'] * 10 - 1e-6) / 10000:.4f}", sdc.read_text())
assert clocks == 1, f"{sdc} needs one clock with a period"
clock.write_text(text)
syn = measure("synthesis", prp, clock, "--set", "synth.fanout.output_buffers=false", *extra)
delay, area = (syn[k] / ref[k] for k in ("delay_ps", "area"))
for label, m in (("reference", ref), ("synthesis", syn)):
    print(f"{label:9s} area {m['area']:.6f} delay {m['delay_ps']:7.2f} ps cells {m['cells']:3d} area*delay^2 {m['adp2']:.4e}")
print(f"delay ratio {delay:.3f} (tolerance {tolerance}), area ratio {area:.3f}, area*delay^2 ratio {syn['adp2'] / ref['adp2']:.3f}")
assert delay <= 1 + tolerance, f"{case}: synthesis is {delay:.3f}x as slow as the reference; compare {root}/synthesis.v with {netlist}"
