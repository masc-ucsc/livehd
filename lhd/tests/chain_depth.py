#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Time long serial expressions between flops, before any BSYN cover repair."""
import json
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import seq_library

root = Path(os.environ["TEST_TMPDIR"])
lib, _ = seq_library(root)
n = int(sys.argv[1])
sdc = root / "chain.sdc"
sdc.write_text("create_clock -period 2 -name clk [get_ports clk]\n"
               "set_input_delay -clock clk 0.3 [get_ports a]\n"
               "set_output_delay -clock clk 0.1 [all_outputs]\n")


def check(name, width, result_bits, body, gates_per_level):
    top = name + str(n)
    work = root / top
    source = root / (top + ".v")
    source.write_text(f"""module {top}(input clk, input [{width-1}:0] a, output reg [{result_bits-1}:0] q);
  reg [{width-1}:0] x;
  {"reg" if name == "ifelse" else "wire"} [{result_bits-1}:0] y;
  {body}
  always @(posedge clk) begin x <= a; q <= y; end
endmodule
""")
    subprocess.run(["lhd/lhd", "synth", source, "--top", top, "--workdir", work,
                    "--set", "synth.mapper=bsyn", "--set", "synth.covers=false",
                    "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
                    "--result-json", work.with_suffix(".json")], check=True)
    design, = json.loads((work / "synth/timing.json").read_text())["designs"]
    path = design["path"]
    assert path[0]["pin"].endswith(":CLK") and path[1]["pin"].endswith(":Q"), path[:2]
    assert path[-1]["pin"].endswith(":D"), path[-1]
    # One input/output pin pair per gate. A mux level takes several gates,
    # and multi-operand additions have compressors and a final carry network.
    depth, extra = divmod(len(path) - 3, 2)
    print(top, depth, "gates")
    assert not extra and 0 < depth <= gates_per_level * n.bit_length(), (top, depth)


for name, op in [("and", "&"), ("or", "|"), ("xor", "^"), ("add", "+")]:
    bits = 8 if name == "add" else 1
    terms = [f"x[{bits*i} +: {bits}]" for i in range(n + 1)]
    expression = f" {op} ".join(terms)
    check(name, (n + 1) * bits, 15 if bits == 8 else 1, f"assign y = {expression};", 7 if bits == 8 else 2)

arms = "\n    else ".join(f"if (x[{i}]) y = x[{n+i}];" for i in range(n))
check("ifelse", 2*n + 1, 1, f"always @* begin\n    {arms}\n    else y = x[{2*n}];\n  end", 4)
