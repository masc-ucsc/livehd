# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check generated architectures and prove the actual bound netlists."""

import os
import re
from pathlib import Path

from compare import measure

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("tech/lhdfake2n/base/cells.lib")


def generate(kind, width, rtl=None):
    recipe, _, _, _, _, log = measure("lhd/lhd", root, lib, "bsyn", kind, width, True, node="2", verify=True,
                                       extra=["synth.ware.direct=fastest", "synth.delay=25"], text=rtl, period=0.025)
    assert "input_fanout=1 " in log, log[-800:]
    return recipe, (root / f"bsyn_{kind}{width}_1.mapped.v").read_text()


# The library lacks OAI21. A missing compound must not disqualify a prefix.
recipe, net = generate("add", 32)
assert recipe.startswith("parallel-add-") and "_g_cla_" in net, recipe

# Bind both outputs of dedicated compressors even with a separate prefix tail.
recipe, net = generate("mul", 6)
assert recipe.startswith("paired-product-parallel-") and "_g_cla_" in net, recipe
assert "FA _g_csa" in net and "HA _g_csa" in net, recipe

# An incomplete last group with two independent write lanes exercises select
# polarity, word order, and the write decoder in the same proof.
recipe, net = generate("rf", 8, """module m(input clk, input [3:0] a,b,c, input [7:0] d, input we, output [7:0] y);
  reg [7:0] data [0:11];
  always @(posedge clk) begin
    if (we) data[a][3:0] <= d[3:0];
    if (c[0]) data[a][7:4] <= d[7:4];
  end
  assign y=data[b];
endmodule
""")
assert recipe.startswith("register-file-binary-mux4") and "MUX4 _g_rd" in net, recipe


def constant(width, expr, plan, extra_bit=False):
    rtl = f"module m(input clk, input [{width-1}:0] a, output [{width-1+int(extra_bit)}:0] y); assign y={expr}; endmodule"
    result = measure("lhd/lhd", root, lib, "bsyn", "add", width, True, node="2", verify=True, ports="a*",
                     extra=[f"pass.bsyn.ware_plan=*={plan}"], text=rtl)
    assert result[0] == ("constant-add-csla" if plan == "csla" else "constant-add-prefix"), result[:5]
    return (root / f"bsyn_add{width}_1.mapped.v").read_text()


# Twelve low wires, then five groups. The first group has no incoming
# carry. Each subsequent group uses one XOR/XNOR and three muxes.
net = constant(32, "a+4096", "csla")
assert net.count("MUX2 _g_cpa_") == 12
assert min(map(int, re.findall(r"_g_(?:cpa|cla|input)_r\d+_c(\d+)_", net))) == 12
assert "NAND8 _g_cla_" in net

# Exercise each possible nibble, a partial last group and carry-out.
constant(64, "a+64'hfedcba9876543201", "csla", True)
constant(19, "a+19'h19c54", "csla", True)
net = constant(32, "a-1", "carry1")
assert "NOR8 _g_cla_" in net and "MUX2 _g_cpa_" not in net


def registered_sum(period_ps, mode="auto", value=4096):
    work = root / f"sum_{period_ps}_{mode}_{value}"
    work.mkdir()
    rtl = f"""module m(input clk, input [31:0] a, output reg [31:0] y);
      reg [31:0] ar;
      always @(posedge clk) begin ar <= a; y <= ar + 32'd{value}; end
    endmodule"""
    # Keep the same native prefix for the decision to try a generated adder.
    result = measure("lhd/lhd", work, lib, "bsyn", "add", 32, mode != "false", verify=True, ports="a*",
                     extra=["pass.bsyn.topology=mixed", f"synth.ware.direct={mode}", f"synth.delay={period_ps}", "synth.backsynth.virtual_buffers=true"],
                     text=rtl, period=period_ps / 1000, search=True)
    return result[2:4], result[-1].count('"code":"ware-direct"')


# Where only the top bits change, no generated form can save area, so none is tried.
top_bits = registered_sum(125, "false", 1 << 30)[0]
assert registered_sum(125, value=1 << 30) == (top_bits, 0)
# A generated cover that loses leaves the netlist as it was. An explicit
# choice still runs, and at a loose clock ripple saves area.
native, _ = registered_sum(125, "false")
assert registered_sum(125)[0] == native
assert registered_sum(125, "fastest")[1] == 1
(area, delay), trials = registered_sum(275)
assert trials == 1 and area < native[0] and delay < 275
# A tight auto budget already chose the fastest local circuit.
assert registered_sum(65)[1] == 2
# The native tree's late branches must not eat the replacement's budget.
assert registered_sum(240, value=0x12345678)[1] > 0
