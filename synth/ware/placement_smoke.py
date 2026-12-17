# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""One bank definition, independently movable occurrences and a free-start control."""

import csv
import json
import os
from pathlib import Path

from compare import measure
from memory_map import report

tech = Path("tech/lhdfake2n/base")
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
    flags = ["synth.place.utilization=0.30", "synth.place.macro.ware_as_macro=memory,add", "synth.flatten=false", "synth.place=true", "synth.place.legalize=true", "synth.place.iterations=80",
             "synth.place.grid.density=8", "synth.rcx_rules=", f"synth.lef={tech}/tech.lef,{tech}/cells.lef", f"synth.ware.seed={seed}"]
    recipe, _, _, _, _, log = measure("lhd/lhd", work, tech / "cells.lib", "bsyn", "rf", 4, True, verify=True, extra=flags, text=source)
    assert recipe == "register-file-binary", recipe
    assert ("initialized 2 movable ware groups" in log) == (seed == "true"), log[-800:]
    place = json.loads((work / "bsyn_rf4_1.json").read_text())["qor"]["place"]
    assert place["legal"], place
    assert not (work / "bsyn_rf4_1/synth/place/macro/out.def").exists()

    if seed == "false":
        continue
    view = work / "placed.html"
    report(work / "bsyn_rf4_1/synth/place/out.def", [tech / "cells.lef"], view, "test", "placed")
    with view.with_suffix(".csv").open() as rows:
        banks = {r["instance"]: r for r in csv.DictReader(rows)}
    assert set(banks) == {"l.data", "r.data"}, banks
    assert all(int(b["storage"]) == 32 and int(b["read"]) > 0 for b in banks.values())
    assert "/*DATA*/" not in view.read_text()
    # A fresh mapping after an edit reads the port times of the previously
    # placed bank even though it has no cut literals in the physical record.
    edited = source.replace("z=v^d", "z=v|d")
    recipe, _, _, _, _, log = measure("lhd/lhd", work, tech / "cells.lib", "bsyn", "rf", 4, True,
                                      verify=True, extra=[*flags, "synth.ware.direct=auto"], text=edited)
    assert recipe == "register-file-binary", recipe
    measured = [int(line.split("measured_ports=")[1].split('"')[0]) for line in log.splitlines() if '"code":"ware-direct"' in line]
    assert measured and all(count > 0 for count in measured), log[-800:]
