#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Gate only clocked SRAM accesses with slack to spare in the actual mapped design."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, "lhd/tests")
from sky130_fixture import seq_library  # noqa: E402

root = Path(os.environ["TEST_TMPDIR"])
library = Path("lhd/tests/abc_icg_q.lib")
source = root / "bank.sv"
rtl = """module top(input clk, we, input [5:0] a, wa, input [15:0] wd, input [7:0] data,
  output [15:0] y, output slow);
  reg [15:0] bank [0:63];
  always @(posedge clk) if (we) bank[wa] <= wd;
  assign y = bank[a];
  assign slow = ^data;
endmodule
"""
source.write_text(rtl)
constraints = """create_clock -name clk -period 100 [get_ports clk]
set_input_delay 1 -clock clk [get_ports {a wa wd we data}]
set_output_delay 80 -clock clk [get_ports slow]
set_output_delay 1 -clock clk [get_ports y]
"""


def synth(tag, *settings, gated=0, lib=library, sdc=constraints, bank="bank", lef=None, scratch=False):
    work = root / tag
    output, report = root / (tag + ".v"), root / (tag + ".json")
    cmd = ["lhd/lhd", "synth", str(source), "--top", "top", "--emit", f"verilog:{output}",
           "--result-json", report, "--set", f"synth.liberty={lib}", "--set", "synth.memory=sram",
           "--set", "synth.memory.max_bits=256", "--set", "synth.route=false"]
    if not scratch:
        cmd.extend(["--workdir", work])
    if lef:
        cmd.extend(["--set", "synth.place=true", "--set", f"synth.lef=inou/lefdef/tests/data/sky130hd.tlef,{lef}",
                    "--set", "synth.rcx_rules=", "--set", "synth.place.timing_driven=false", "--set", "synth.place.iterations=80",
                    "--set", "synth.place.grid.density=8"])
    else:
        cmd.extend(["--set", "synth.place=false"])
    if sdc:
        timing = root / (tag + ".sdc")
        timing.write_text(sdc)
        cmd.extend(["--set", f"synth.sdc={timing}"])
    for setting in settings:
        cmd.extend(["--set", setting if setting.startswith("pass.") else "synth." + setting])
    run = subprocess.run(cmd, text=True, capture_output=True)
    assert run.returncode == 0, (tag, run.stderr[-900:])
    net = output.read_text()
    qor = json.loads(report.read_text())["qor"]
    macro = re.search(rf"^cgen_memory_\w+ {bank}\((.*?)\n\);", net, re.M | re.S)[1]
    gate = re.search(r"^\w+ sram_icg_\w+\((.*?)\n\);", net, re.M | re.S)
    assert bool(gate) == bool(gated), (tag, macro, qor.get("sram_clock"))
    if not lef:
        assert ".rd_enable_0(1'h1)" in macro
    if gated:
        assert qor["sram_clock"]["gated"] == gated
        assert ".CLK(clk)" in gate[1]
        assert ".clk(" + re.search(r"\.GCLK\((\w+)\)", gate[1])[1] + ")" in macro
    else:
        assert ".clk(clk)" in macro and "sram_or_" not in net
    return qor, net, macro, gate[1] if gated else None


def worst(qor):
    return qor["sta"]["designs"][0]["setup_summary"]["worst_setup"]


control, _, _, _ = synth("off", "clock.gate=false")
good, _, memory, icg = synth("bank", gated=1)
assert ".wr_enable_0(we)" in memory and ".GATE(we)" in icg
assert worst(good)["slack_ps"] == worst(control)["slack_ps"] > 0
assert good["sram_clock"]["added_area"] == 8
# Scratch runs export Verilog and time the gated graph directly in memory.
scratch, _, _, _ = synth("scratch", gated=1, scratch=True)
assert scratch["sram_clock"] == good["sram_clock"]
assert worst(scratch)["slack_ps"] == worst(good)["slack_ps"]
# Reuse the same workdir with a different critical path, then restore the original constraint.
critical_read = constraints.replace("80 -clock clk [get_ports slow]", "1 -clock clk [get_ports slow]").replace(
    "1 -clock clk [get_ports y]", "80 -clock clk [get_ports y]")
critical, _, _, _ = synth("bank", sdc=critical_read)
assert worst(critical)["endpoint"].startswith("y[") and worst(critical)["slack_ps"] > 0
synth("bank", gated=1)
# A violation elsewhere leaves the bank eligible, even when its own read path
# misses setup by less. In both cases WNS and TNS must match the ungated control.
negative_sdc = constraints.replace("period 100", "period 70")
negative, _, _, _ = synth("negative", sdc=negative_sdc, gated=1)
assert worst(negative)["endpoint"] == "slow" and worst(negative)["slack_ps"] < 0
# With real wire delay, the gate must not lengthen the unrelated path to slow in the final report.
wire_off, _, _, _ = synth("wire_off", "clock.gate=false", "wire_rc=10,2", sdc=negative_sdc)
for _ in range(2):  # cold and warm
    wire_on, _, _, _ = synth("wire_on", "wire_rc=10,2", sdc=negative_sdc, gated=1)
    before = wire_off["sta"]["designs"][0]
    after = wire_on["sta"]["designs"][0]
    assert after["area"] == before["area"] + wire_on["sram_clock"]["added_area"]
    assert after["wns"] == before["wns"] < 0 and after["tns"] == before["tns"]
both_sdc = negative_sdc.replace("1 -clock clk [get_ports y]", "72 -clock clk [get_ports y]")
ref, _, _, _ = synth("both_off", "clock.gate=false", sdc=both_sdc)
both, _, _, _ = synth("both", sdc=both_sdc, gated=1)
assert worst(both)["endpoint"] == "slow"
assert worst(both)["slack_ps"] == worst(ref)["slack_ps"] == worst(negative)["slack_ps"]
assert both["sta"]["designs"][0]["tns"] == ref["sta"]["designs"][0]["tns"] < negative["sta"]["designs"][0]["tns"]
critical_neg, _, _, _ = synth("critical_neg", sdc=critical_read.replace("period 100", "period 70"))
assert worst(critical_neg)["endpoint"].startswith("y[") and worst(critical_neg)["slack_ps"] < 0
synth("untimed", "timing=false")
synth("unconstrained", sdc=None)
synth("large", "clock.gate_min_bits=1025")
synth("protected", "clock.data_input=we")

# The clock and write-enable connections must reach the placed macro as well.
sky, lef = seq_library(root)
placed, _, memory, icg = synth("placed", gated=1, lib=sky, lef=lef)
assert ".wr_enable_0(we)" in memory and ".GATE(we)" in icg and worst(placed)["slack_ps"] > 0
physical = (root / "placed/synth/place/out.def").read_text()
assert re.search(r"\( sram_icg_\w+ GCLK \) \( bank clk \)", physical)

# Only the new enable endpoint becomes critical. Roll back the real mapped edit.
late = root / "late.lib"
late.write_text(library.read_text().replace('values("0.05")', 'values("84")'))
reverted, _, _, _ = synth("late", lib=late)
assert reverted["sram_clock"] == {"candidates": 1, "gated": 0, "added_area": 0}
assert worst(reverted)["slack_ps"] == worst(control)["slack_ps"]
# A new ICG miss must be rejected even when the existing worst path is later.
failing_gate = root / "failing_gate.lib"
failing_gate.write_text(library.read_text().replace('values("0.05")', 'values("73")'))
miss, _, _, _ = synth("icg_miss", lib=failing_gate, sdc=negative_sdc)
assert miss["sram_clock"]["candidates"] == 1 and miss["sram_clock"]["gated"] == 0
assert miss["sta"]["designs"][0]["tns"] == negative["sta"]["designs"][0]["tns"]
source.write_text(rtl.replace("if (we) ", ""))
synth("always")
# Two independent writes must each open the gate. The fixture has NOR and INV, no OR cell.
source.write_text(rtl.replace("if (we) bank[wa] <= wd;", "begin if (we) bank[wa] <= wd; if (data[0]) bank[a] <= {wd[7:0],wd[15:8]}; end"))
_, text, memory, icg = synth("ports", gated=1)
enables = re.findall(r"\.wr_enable_\d+\((\w+)\)", memory)
assert len(enables) == 2 and len(set(enables)) == 2
nor = re.search(r"^NOR2x1 sram_or_\w+\((.*?)\n\);", text, re.M | re.S)[1]
inv = re.search(r"^INVx1 sram_inv_\w+\((.*?)\n\);", text, re.M | re.S)[1]
assert sorted(re.findall(r"\.[AB]\((\w+)\)", nor)) == sorted(enables)
assert ".A(" + re.search(r"\.Y\((\w+)\)", nor)[1] + ")" in inv
assert ".GATE(" + re.search(r"\.Y\((\w+)\)", inv)[1] + ")" in icg
synth("late_ports", lib=late)


# A mask can have independent lanes. Both bits of the second port must reach the OR tree.
# It has an address of its own: two writes at one address are one masked port.
source.write_text(rtl.replace("if (we) bank[wa] <= wd;",
                              "begin if (we) bank[wa][7:0] <= wd[7:0]; if (data[0]) bank[a][15:8] <= wd[15:8]; end"))
_, text, memory, _ = synth("mask", gated=1)
mask = re.search(r"\.wr_enable_1\((\w+)\)", memory)[1]
for bit in (0, 1):
    lane = re.search(rf"assign (\w+) = {mask}\[{bit}\];", text)[1]
    assert re.search(rf"^NOR2x1 sram_or_\w+\([^;]+\.[AB]\({lane}\)", text, re.M)

# The first bank would take the critical path. Keep the second gate after rechecking the reduced design.
source.write_text(rtl.replace("output slow", "output [15:0] z, output slow").replace(
    "assign y = bank[a];", "assign y = bank[a]; reg [15:0] alt [0:63]; "
    "always @(posedge clk) if (data[1]) alt[wa] <= wd; assign z = alt[a];"))
partial = root / "partial.lib"
partial.write_text(library.read_text().replace('values("0.05")', 'values("15")'))
mixed_sdc = constraints.replace("wd we data}]", "wd data}]\nset_input_delay 70 -clock clk [get_ports we]")
mixed, text, _, _ = synth("mixed", gated=1, lib=partial, sdc=mixed_sdc, bank="alt")
assert mixed["sram_clock"] == {"candidates": 2, "gated": 1, "added_area": 8}
assert re.search(r"^cgen_memory_\w+ bank\([^;]+\.clk\(clk\)", text, re.M)
assert worst(mixed)["slack_ps"] == worst(control)["slack_ps"]

# An extra load on the inverter costs 100 ps at bank's already late write pin.
# WNS stays at slow, but accepting both gates would deepen this violation.
source.write_text(source.read_text().replace("if (we)", "if (!we)"))
loaded = root / "loaded.lib"
cells = library.read_text().replace("cell(INVx1)", """lu_table_template(load_delay) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.1, 1");
    index_2 ("0.0, 50");
  }
  cell(INVx1)""")
for edge in ("cell_rise", "cell_fall"):
    cells = cells.replace(edge + '(scalar){values("0.1");}', edge + '(load_delay){values("0.1,5.1","0.1,5.1");}', 1)
loaded.write_text(cells)
write_sdc = negative_sdc.replace("wd we data}]", "wd data}]\nset_input_delay 68.9 -clock clk [get_ports we]")
baseline, _, _, _ = synth("loaded_off", "clock.gate=false", lib=loaded, sdc=write_sdc)
kept, text, _, _ = synth("loaded", gated=1, lib=loaded, sdc=write_sdc, bank="alt")
assert kept["sram_clock"] == {"candidates": 2, "gated": 1, "added_area": 8}
assert re.search(r"^cgen_memory_\w+ bank\([^;]+\.clk\(clk\)", text, re.M)
assert worst(kept)["slack_ps"] == worst(baseline)["slack_ps"] < 0
assert kept["sta"]["designs"][0]["tns"] == baseline["sta"]["designs"][0]["tns"] < baseline["sta"]["designs"][0]["wns"]

# The same memory definition is used twice. A critical path in either occurrence must veto both.
source.write_text("""module ram(input clk, we, input [5:0] a, wa, input [15:0] wd, output [15:0] y);
  reg [15:0] bank [0:63];
  always @(posedge clk) if (we) bank[wa] <= wd;
  assign y = bank[a];
endmodule
module top(input clk, we, input [5:0] a, wa, input [15:0] wd, input [7:0] data,
  output [15:0] y, z, output slow);
  ram u0(clk, we, a, wa, wd, y);
  ram u1(clk, data[0], wa, a, wd, z);
  assign slow = ^data;
endmodule
""")
shared, text, _, _ = synth("shared", "pass.color.reuse_min_ge=0", gated=2)
assert text.count("DLCLKPx1 sram_icg_") == 1 and shared["sram_clock"]["added_area"] == 16
for port in ("y", "z"):
    rejected, _, _, _ = synth("shared_" + port, "pass.color.reuse_min_ge=0", sdc=critical_read.replace("[get_ports y]", f"[get_ports {port}]"))
    assert worst(rejected)["endpoint"].startswith(port + "[")
