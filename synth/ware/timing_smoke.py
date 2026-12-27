# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check BSYN's final objectives and the timing left to two equal-width sums."""

import json
import re

from compare import prove, run
from generator_fixture import lib, root

rtl = root / "m.v"
rtl.write_text("""module m(input clk, input [15:0] a,b,c,d, output [16:0] y,z);
  assign y=(a+b)^17'h1234;
  assign z=c+d;
endmodule
""")
clock = root / "clock.sdc"
clock.write_text("""create_clock -name clk -period 0.76 [get_ports clk]
set_input_delay -clock clk 0.2 [get_ports {a* b*}]
set_input_delay -clock clk 0 [get_ports {c* d*}]
set_output_delay -clock clk 0.1 [get_ports y*]
set_output_delay -clock clk 0 [get_ports z*]
""")


def synth(mode):
    work = root / mode
    report = root / f"{mode}.json"
    log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--result-json", report,
               "--set", "synth.mapper=bsyn", "--set", "synth.backsynth.virtual_buffers=true", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={clock}",
               "--set", "synth.delay=760", "--set", f"synth.ware.direct={mode}", "--stats", "-d", "ware-window"])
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
# The smallest adder misses. 760 - 200 input delay - 100 output delay - measured XOR and wire delay.
assert late["recipe"] == "auto" and 400 < late["target_ps"] < 500, plan
assert early["recipe"] == "smallest" and 750 < early["window_ps"] <= 760, plan

# The first generated adder misses. Its automatic replacement meets setup
# inside the window, so fastest deserves a trial even with positive slack.
# The select of all sum bits needs a fanout tree.
rtl.write_text("""module m(input clk, s, input [31:0] a,b, output reg [31:0] y);
  reg [31:0] ar,br;
  reg sr;
  always @(posedge clk) begin
    ar <= a;
    br <= b;
    sr <= s;
    y <= (ar + br) & {32{sr}};
  end
endmodule
""")
clock.write_text("create_clock -name clk -period 0.35 [get_ports clk]\n")


def registered(name, *settings):
    work = root / name
    report = root / f"{name}.json"
    log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--result-json", report,
               "--set", "synth.mapper=bsyn", "--set", "synth.backsynth.virtual_buffers=true", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={clock}",
               "--stats", "-d", "ware-window", *[arg for setting in settings for arg in ("--set", setting)]])
    return json.loads(report.read_text()), log


defer = "synth.place.virtual_data_buffers.realize=false"
cap = "synth.fanout.max=16"
auto, log = registered("near", defer, cap)
slack = float(re.search(r"ware2 _g_add_\S+ slack_ps=([\d.]+)", log)[1])
assert 0 < slack < 35 and "backward cover ware3 " in log, log[-1500:]
_, narrow = registered("narrow", defer, "synth.timing.window_percent=1")
assert "backward cover ware2 " in narrow and "backward cover ware3 " not in narrow, narrow[-1500:]
# Keep the area objective for two passing covers. Native area in the
# comparison must include the same data buffers as the standalone run.
decision, = (s for s in auto["recipe"] if s.startswith("synth.ware.auto "))
assert "kept=generated" in decision, decision
# The early area ranking must not suppress the final winner on a warm run.
for _ in range(2):
    replay, replay_log = registered("near", defer, cap)
    assert any(s.startswith("synth.ware.auto kept=generated ") for s in replay["recipe"]), replay_log[-1500:]
    assert abs(replay["qor"]["bsyn"]["selected"]["cell_area"] - auto["qor"]["bsyn"]["selected"]["cell_area"]) < 1e-6
    assert replay["qor"]["sta"]["designs"][0]["wns"] >= 0
# The tree estimate describes the netlist before the cell rounds.
native, _ = registered("native", "synth.ware.direct=false", "synth.backsynth.cell_work=0", cap)
built, = (s for s in native["recipe"] if s.startswith("synth.fanout.realized "))
count, estimate = map(int, re.search(r"buffers=(\d+).*estimated: buffers=(\d+)", built).groups())
score = native["qor"]["bsyn"]["selected"]
assert count == estimate == score["virtual_buffers"] > 0 and score["virtual_area"] > 0, (built, score)
assert abs(float(re.search(r"BSYN area=([\d.]+)", decision)[1]) - score["cell_area"]) < 0.001, (decision, score)
estimated_wns = float(re.search(r"WNS=([-\d.]+)", built)[1])
actual_wns = native["qor"]["sta"]["designs"][0]["wns"] * 1000
assert abs(estimated_wns - actual_wns) < 2, (built, actual_wns)
prove("lhd/lhd", root, lib, rtl, root / "near")
