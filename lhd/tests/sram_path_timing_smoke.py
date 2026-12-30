#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Paths through a generated memory have the times of its macro in every step of the synthesis, not only in the last report.
A word can feed several cells of the region around the memory, and the netlist still passes the fanout check."""
from pathlib import Path
import json
import os
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
source = root / "bank.v"
# Read data goes back to the write port in the same cycle: the slowest path is an access with logic behind it. One operation
# brings data from outside. Without it no word ever depends on an input, and the memory goes away.
source.write_text("""module bank(input clk, input [4:0] ra, rb, wa, input we, input [1:0] op, input [15:0] d, output reg [15:0] q);
  reg [15:0] words [0:31];
  reg [15:0] load;
  reg [4:0] a, b, w;
  reg [1:0] f;
  reg en;
  wire [15:0] x = words[a], y = words[b];
  wire [15:0] z = f == 0 ? x + y : f == 1 ? x - y : f == 2 ? x ^ y : load;
  always @(posedge clk) begin
    a <= ra; b <= rb; w <= wa; f <= op; en <= we; load <= d; q <= z;
    if (en) words[w] <= z;
  end
endmodule
""")
sdc = root / "bank.sdc"
sdc.write_text("create_clock -name clk -period 0.001 [get_ports clk]\n")
result, work = root / "result.json", root / "work"
cmd = ["lhd/lhd", "synth", str(source), "--top", "bank", "--workdir", str(work), "--stats", "--result-json", str(result)]
for option in ["synth.liberty=tech/lhdfake2n/base/cells.lib", f"synth.sdc={sdc}", "synth.memory=sram", "synth.memory.max_bits=257"]:
    cmd += ["--set", option]
run = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
assert run.returncode == 0, (run.stderr[-2000:], json.loads(result.read_text()).get("error"))

view = next((work / "synth/sram").glob("*.lib")).read_text()
read = view[view.index("bus(rd_dout_0)"):]
access = 1000 * float(re.search(r'cell_rise.*?values\s*\([\s\\]*"([0-9.]+)', read, re.S).group(1))
assert access > 100, read[:600]
report = json.loads(result.read_text())["qor"]["sta"]["designs"][0]
# What the steps report on their way. A path without the memory in it would be shorter than one access.
reach = [float(x) for x in re.findall(r"aim after [^:]*: clk reaches ([0-9.]+) ps", run.stdout + run.stderr)]
assert len(reach) >= 2 and min(reach) > access, (access, reach)
period = report["setup_summary"]["clock_frequencies"]["clk"]["min_period_ps"]
assert period > access, (period, access)
print("PASS")
