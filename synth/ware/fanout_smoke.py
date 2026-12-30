# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Count the real loads of generated banks and adders with a common carry input."""
import json

from compare import measure, prove, run, source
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
            if n["role"] == "clock" and n["kind"] == "input":
                assert n["virtual"] and n["limit"] == 0 and n["budget"] == 3, n
                assert n["loads"] == len(n["sinks"]) and all(s["clock"] for s in n["sinks"]), n
                continue
            assert not n["virtual"] and n["limit"] == (3 if n["role"] == "clock" else 4), n
            assert n["loads"] == len(n["sinks"]) <= n["limit"], n
        if name == "carry":
            assert audit["color_fanout"]["broadcast"]
        prove("lhd/lhd", root, lib, rtl, work)

# A product bit feeds multiple partial products. Its local price includes
# input isolation, but only realization may put those cells in the netlist.
for cap, realize in ((3, False), (3, True), (24, False), (24, True)):
    # No net needs a tree under the larger cap. Only a plan with an entry stage for every net has buffers there.
    entries = ["synth.fanout.deadline=false"] if cap == 24 else []
    recipe, _, _, _, _, log = measure(
        "lhd/lhd", root, lib, "bsyn", "mul", 4, True, verify=True,
        extra=["synth.backsynth.virtual_buffers=true", f"synth.fanout.max={cap}", "synth.fanout.audit=true",
               f"synth.place.virtual_data_buffers.realize={str(realize).lower()}", *entries])
    assert "product" in recipe and "virtual_inputs=true" in log, log[-1200:]
    net = (root / "bsyn_mul4_1.mapped.v").read_text()
    assert "_g_input_" not in net
    qor = json.loads((root / "bsyn_mul4_1.json").read_text())["qor"]
    # All eight input bits have four loads. The entry cost is present even
    # when no net exceeds the cap.
    assert qor["bsyn"]["selected"]["virtual_buffers"] >= 8
    audit = json.loads((root / "bsyn_mul4_1/synth/fanout.json").read_text())
    data = [n for n in audit["nets"] if n["role"] == "data"]
    if realize:
        assert "B17 " in net and all(n["loads"] <= cap and not n["virtual"] for n in data)
    else:
        assert "B17 " not in net and any(n["virtual"] and n["loads"] == 4 for n in data)

# Timing pressure must not switch an alternative cover to early regional trees.
_, _, _, _, _, log = measure("lhd/lhd", root, lib, "bsyn", "mul", 4, False, search=True, period=0.001,
                             extra=["synth.backsynth.virtual_buffers=true", "synth.fanout.max=3"])
assert "synth.fanout.realized" in log and "backward cover branches " not in log, log
