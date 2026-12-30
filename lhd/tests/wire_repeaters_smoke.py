#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The long wires to a large macro and to the ports get repeaters before there is a placement (synth.fanout.repeaters), and nets with
many readers narrower trees. The clock gets shorter, the logic stays the same, and a design with an edit gets them again. A run with a
placement plans the buffers there, and before it only nets beyond a limit of the library are divided."""
from pathlib import Path
import json
import os
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
source = root / "bank.v"
# The read data go to a port of the design, to a register and through a parity: one wire for the port and one for the logic.
text = """module bank(input clk, input we, sel, input [9:0] a, b, input [63:0] d, output [63:0] y, output reg p);
  reg [63:0] words [0:1023];
  reg [63:0] r;
  reg [9:0] ra, wa;
  reg en;
  wire [63:0] x = words[ra];
  always @(posedge clk) begin
    ra <= sel ? a : b; wa <= b; en <= we; r <= d ^ x; p <= ^x;
    if (en) words[wa] <= r;
  end
  assign y = x;
endmodule
"""
source.write_text(text)
sdc = root / "bank.sdc"
sdc.write_text("create_clock -name clk -period 0.001 [get_ports clk]\nset_input_delay 0 -clock clk [all_inputs]\nset_output_delay 0 -clock clk [all_outputs]\n")
lib = "tech/lhdfake2n/base/cells.lib"


def lhd(*args):
    result = root / "result.json"
    run = subprocess.run(["lhd/lhd", *map(str, args), "--result-json", str(result)], capture_output=True, text=True, timeout=200)
    data = json.loads(result.read_text())
    assert run.returncode == 0, (run.stderr[-2000:], data.get("error"))
    return data, run.stdout + run.stderr


def synth_args(work, *options):
    args = ["synth", source, "--top", "bank", "--workdir", root / work, "--stats"]
    for option in [f"synth.liberty={lib}", f"synth.sdc={sdc}", "synth.memory=sram", *options]:
        args += ["--set", option]
    return args


def synth(work, *options):
    data, log = lhd(*synth_args(work, *options), "--emit", f"verilog:{root}/{work}.v")
    clock = data["qor"]["sta"]["designs"][0]["setup_summary"]["clock_frequencies"]["clk"]
    return clock["min_period_ps"], len(re.findall(r"\bxr_\w+", (root / f"{work}.v").read_text())), log


plain, none, quiet = synth("plain", "synth.fanout.repeaters=false")
period, buffers, log = synth("work")
assert none == 0 and buffers > 200, (none, buffers)
for step in ("repeaters: ", "narrower trees: "):
    assert step in log and step not in quiet, (step, log[-2000:])
# The trees that the mapping planned are narrow already. They are built beside the buffers of the outputs.
built = re.search(r"synth\.fanout\.realized .*\bbuffers=(\d+) .*\boutputs=(\d+) .* estimated: ", log)
assert built and int(built[1]) > int(built[2]) > 0, log[-2000:]
assert period < 0.85 * plain, (period, plain)  # an access of the memory takes most of it

lhd("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells")
proof, _ = lhd("lec", "--ref", f"verilog:{source}", "--impl", f"lg:{root}/work/synth/net", "--lib", f"lg:{root}/cells", "--top", "bank",
               "--workdir", root / "lec", "--set", "formal.effort=proof")
assert proof["lec"]["verdict"].startswith("proven"), proof["lec"]

source.write_text(text.replace("p <= ^x;", "p <= ^x[62:0];"))
edited, again, _ = synth("work")
assert again > 200 and edited < 1.1 * period, (again, buffers, edited, period)

# With early realization explicitly selected for placement, the outputs of
# this memory exceed a library limit and receive buffers before placement.
lefs = ",".join(f"tech/lhdfake2n/base/wireframe{kind}.lef" for kind in (".tech", ""))
place = ("synth.place=true", f"synth.lef={lefs}", "synth.rcx_rules=")
_, log = lhd(*synth_args("placed", *place, "synth.place.virtual_data_buffers.realize=true"), "--until", "pass.bsyn")
assert any(map(int, re.findall(r"narrower trees: .* got (\d+) buffer", log))) and "repeaters: " not in log, log[-2000:]
# Automatic placement leaves both types of buffers to the physical plan.
data, log = lhd(*synth_args("deferred", *place), "--until", "pass.bsyn")
assert "narrower trees: " not in log and "repeaters: " not in log, log[-2000:]
assert not any(s.startswith("synth.fanout.realized") for s in data["recipe"]), data["recipe"]
# A search without virtual trees would time the wide nets of this design as direct ones. They get trees for it, and the placement of a
# routed run takes these away for its own.
source.write_text("""module bank(input clk, input [2:0] s, input [31:0] d, output reg [31:0] q);
  reg [2:0] t;
  reg [31:0] r;
  reg [255:0] m;
  integer i;
  always @(posedge clk) begin
    t <= s; r <= d;
    for (i = 0; i < 8; i = i + 1)
      m[32*i +: 32] <= (t[0] ^ t[1]) & t[2] ? {m[32*i +: 31], r[i]} ^ {32{r[31-i]}} : m[32*((i+5)%8) +: 32] + r;
    q <= m[31:0] ^ m[255:224];
  end
endmodule
""")
_, log = lhd(*synth_args("direct", *place, "synth.route=true", "synth.backsynth.virtual_buffers=false"), "--until", "pass.bsyn")
assert any(map(int, re.findall(r"narrower trees: .* got (\d+) buffer", log))), log[-2000:]
print("PASS", plain, period, edited, buffers, again)
