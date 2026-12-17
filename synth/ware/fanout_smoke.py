# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Count the real loads of generated banks and adders with a common carry input."""
import json

from compare import prove, run, source
from generator_fixture import lib, root

# One carry drives six independent additions. The register file has two read
# addresses, a common write enable and a clock with many more loads than its cap.
carry = """module lane(input [3:0] a,b, input cin, output [4:0] sum);
  assign sum = a+b+cin;
endmodule
module m(input clk, input [23:0] a,b, input x,y, output [29:0] q);
  reg cin;
  always @(posedge clk) cin <= x ^ y;
  for (genvar i=0; i<6; i=i+1)
    lane u(a[i*4+:4], b[i*4+:4], cin, q[i*5+:5]);
endmodule
"""
for name, text, expected in (("bank", source("rf", 4), "register-file"), ("carry", carry, "paired-add")):
    rtl = root / f"{name}.v"
    rtl.write_text(text)
    for mode in ("smallest", "false"):
        work = root / f"{name}_{mode}"
        log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "-d", "ware-direct",
                   "--set", f"synth.liberty={lib}", "--set", "synth.timing=false", "--set", "synth.covers=false",
                   "--set", "synth.memory=flops", "--set", f"synth.ware.direct={mode}", "--set", "color.reuse_min_ge=0",
                   "--set", "synth.fanout.max=4", "--set", "synth.fanout.clock_max=3", "--set", "synth.fanout.audit=true"])
        generated = [line for line in log.splitlines() if '"code":"ware-direct"' in line]
        if mode == "smallest":
            assert any(expected in line for line in generated), log[-2000:]
            assert all("input_fanout=1 " in line for line in generated), generated
        else:
            assert not generated, generated
        audit = json.loads((work / "synth/fanout.json").read_text())
        assert audit["checked"]["over"] == audit["unresolved"] == audit["multiple_driver"] == audit["undriven"] == 0
        for n in audit["nets"]:
            assert not n["virtual"] and n["limit"] == (3 if n["role"] == "clock" else 4), n
            assert n["loads"] == len(n["sinks"]) <= n["limit"], n
        if name == "carry":
            assert audit["color_fanout"]["broadcast"]
        prove("lhd/lhd", root, lib, rtl, work)
