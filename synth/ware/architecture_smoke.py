# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check generated architectures and prove the actual bound netlists."""

import os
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
