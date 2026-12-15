# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""One bank definition, independently movable occurrences and a free-start control."""

import json
import os
from pathlib import Path

from compare import measure

tech = Path("inou/lefdef/tests/data")
root = Path(os.environ["TEST_TMPDIR"])
source = """module bank(input clk, input [2:0] a,b, input [3:0] d, input we, output [3:0] y);
  reg [3:0] data [0:7];
  always @(posedge clk) if(we) data[a]<=d;
  assign y=data[b];
endmodule
module m(input clk, input [2:0] a,b,c, input [3:0] d, input we, output [3:0] y,z);
  wire [3:0] v;
  bank l(clk,a,b,d,we,y);
  bank r(clk,c,a,d,we,v);
  assign z=v^d;
endmodule
"""

for seed in ("false", "true"):
    work = root / seed
    work.mkdir()
    flags = ["synth.flatten=false", "synth.place=true", "synth.place.legalize=true", "synth.place.iterations=80",
             "synth.place.grid.density=8", f"synth.lef={tech}/sky130hd.tlef,{tech}/sky130hd.lef", f"synth.ware.seed={seed}"]
    recipe, _, _, _, _, log = measure("lhd/lhd", work, tech / "sky130hd.lib", "bsyn", "rf", 4, True, verify=True, extra=flags, text=source)
    assert recipe == "register-file-binary", recipe
    assert ("initialized 2 movable ware groups" in log) == (seed == "true"), log[-800:]
    place = json.loads((work / "bsyn_rf4_1.json").read_text())["qor"]["place"]
    assert place["legal"], place
