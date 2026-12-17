# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check BSYN's final objectives and the timing left to two equal-width sums."""

import json

from compare import prove, run
from generator_fixture import lib, root

rtl = root / "m.v"
rtl.write_text("""module m(input clk, input [15:0] a,b,c,d, output [16:0] y,z);
  assign y=(a+b)^17'h1234;
  assign z=c+d;
endmodule
""")
clock = root / "clock.sdc"
clock.write_text("""create_clock -name clk -period 0.8 [get_ports clk]
set_input_delay -clock clk 0.2 [get_ports {a* b*}]
set_input_delay -clock clk 0 [get_ports {c* d*}]
set_output_delay -clock clk 0.1 [get_ports y*]
set_output_delay -clock clk 0 [get_ports z*]
""")


def synth(mode):
    work = root / mode
    report = root / f"{mode}.json"
    log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--result-json", report,
               "--set", "synth.mapper=bsyn", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={clock}",
               "--set", "synth.delay=800", "--set", f"synth.ware.direct={mode}", "--stats", "-d", "ware-window"])
    if mode != "false":
        assert f"synth.ware.{mode} kept=" in log, log[-1000:]
        prove("lhd/lhd", root, lib, rtl, work)
    design = json.loads(report.read_text())["qor"]["sta"]["designs"][0]
    assert design["timing_cells_complete"] and design["constraints_complete"]
    return design


base = synth("false")
assert synth("smallest")["area"] <= base["area"]
assert synth("fastest")["wns"] >= base["wns"]
chosen = synth("auto")
assert chosen["wns"] >= 0 and chosen["area"] < base["area"]
plan = json.loads((root / "auto/synth/ware_plan.json").read_text())
late, early = sorted(plan["blocks"], key=lambda b: b["window_ps"])
# 800 - 200 input delay - 100 output delay - measured XOR and wire delay.
assert late["recipe"] == "auto" and 400 < late["target_ps"] < 500, plan
assert early["recipe"] == "smallest" and 750 < early["window_ps"] <= 800, plan
