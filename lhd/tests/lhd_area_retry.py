#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A second core search point must rebuild a specialized module with its full body."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
source = root / "dut.v"
source.write_text("""module driver(input a, output b, c);
  B17 p(.A(a), .Y(b));
  B17 q(.A(a), .Y(c));
endmodule
module dut(input clk, input [7:0] a, b, output reg [8:0] y);
  wire d0, d1;
  (* dont_touch = "true" *) driver pair(a[0], d0, d1);
  reg [7:0] ra, rb;
  always @(posedge clk) begin
    ra <= {a[7:1], d0};
    rb <= b ^ {8{d1}};
    y <= ra + rb;
  end
endmodule
""")
sdc = root / "dut.sdc"
sdc.write_text("create_clock -period 1 -name clk [get_ports clk]\n")
work = root / "work"
args = ["lhd/lhd", "synth", source, "--top", "dut", "--workdir", work, "--until", "global_router"]
# Restrict available tracks so the first point fails and the sparser retry routes.
for setting in (
    f"synth.liberty={tech}/cells.lib",
    f"synth.lef={tech}/tech.lef,{tech}/cells.lef",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    "synth.mapper=bsyn",
    "synth.place=true",
    "synth.route=true",
    "synth.place.learn=on",
    "synth.place.iterations=80",
    "synth.place.grid.density=8",
    "synth.place.legroute.plan.dense=true",
    "synth.place.area_search.start=0.60",
    "synth.place.area_search.max=0.70",
    "synth.place.area_restarts=2",
    "synth.place.legroute.real_share=0.10",
):
    args.extend(["--set", setting])

run = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
assert run.returncode == 0, run.stdout
assert run.stdout.count("core search: utilization ") == 2, run.stdout
definitions = json.loads((work / "synth/synth_groups.json").read_text())["definitions"]
copies = [d for d in definitions if d["module"].startswith("driver__s_")]
assert len(copies) == 1, copies
assert copies[0]["physical_instances"] == 1 and len(copies[0]["members"]) == 2, copies
