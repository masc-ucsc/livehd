#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Clock buffer selection, primary clock continuity and independent gated fanout across hierarchy."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
rtl = root / "bank.v"
rtl.write_text("""module bank(input clk, en, shared, input [15:0] d, output reg [15:0] q);
  always @(posedge clk) if (en) q <= d ^ {16{shared}};
endmodule
""")
text = Path("lhd/tests/abc_icg_q.lib").read_text()
buffer = text[text.index("  cell(BUFx1)"):text.index("  cell(NAND2x1)")].replace("BUFx1", "Pulse").replace("area : 2", "area : 4")
lib = root / "bank.lib"
lef = root / "bank.lef"

for mapper in ("bsyn", "abc"):
    work = root / mapper
    for mark in ("liberty", "signal", "clock", "signal"):
        driver = buffer.replace("area :", "is_clock_cell : true; area :") if mark == "liberty" else buffer
        content = text[:text.rfind("}")] + driver + "}\n"
        # For LEF-only changes leave the Liberty file's modification time unchanged as well.
        if not lib.exists() or lib.read_text() != content:
            lib.write_text(content)
        use = "CLOCK" if mark == "clock" else "SIGNAL"
        lef.write_text(f"""VERSION 5.8 ;
MACRO Pulse
  CLASS CORE ;
  SIZE 1 BY 1 ;
  PIN A DIRECTION INPUT ; USE {use} ; END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; END Y
END Pulse
END LIBRARY
""")
        settings = [f"synth.liberty={lib}", f"synth.lef={lef}", "synth.rcx_rules=", f"synth.mapper={mapper}",
                    "synth.covers=false", "synth.timing=false", "synth.fanout.max=4", "synth.fanout.clock_max=4", "synth.fanout.audit=true"]
        subprocess.run(["lhd/lhd", "synth", str(rtl), "--top", "bank", "--workdir", str(work), "-q",
                        "--emit", f"verilog:{work}/out.v", *[a for opt in settings for a in ("--set", opt)]], check=True)
        audit = json.loads((work / "synth/fanout.json").read_text())
        assert audit["checked"]["over"] == audit["unresolved"] == audit["multiple_driver"] == 0, audit
        stages = [n for n in audit["nets"] if n["kind"] == "buffer"]
        expected = "BUFx1" if mark == "signal" else "Pulse"
        assert {n["type"] for n in stages if n["role"] == "clock"} == {expected}, (mapper, mark, stages)
        assert {n["type"] for n in stages if n["role"] == "data"} == {"BUFx1"}, (mapper, mark, stages)


def clock_nets(mapper, name, mode, source, gated_cap=3):
    design = root / f"{name}.v"
    design.write_text(source)
    work = root / f"{mapper}-{name}"
    settings = [f"synth.mapper={mapper}", "synth.liberty=lhd/tests/abc_icg_q.lib", "synth.covers=false", "synth.timing=false",
                "synth.fanout.audit=true", "synth.fanout.clock_max=3", f"synth.clock.icg_fanout={gated_cap}", "color.reuse_min_ge=0",
                f"synth.place.virtual_clock_buffers.realize={mode}"]
    subprocess.run(["lhd/lhd", "synth", str(design), "--top", "top", "--workdir", str(work), "-q",
                    *[a for setting in settings for a in ("--set", setting)]], check=True)
    audit = json.loads((work / "synth/fanout.json").read_text())
    assert audit["checked"]["over"] == audit["unresolved"] == audit["multiple_driver"] == 0, audit
    return [n for n in audit["nets"] if n["role"] == "clock"]


for mapper in ("bsyn", "abc"):
    # Selecting a clock bit or changing its polarity must not start a derived tree.
    nets = clock_nets(mapper, "edges", "auto", """module top(input [1:0] clk, input [31:0] d, output reg [31:0] q);
  always @(posedge clk[1]) q[31:16] <= d[31:16];
  always @(negedge clk[0]) q[15:0] <= d[15:0];
endmodule
""")
    assert sorted((n["kind"], n["loads"]) for n in nets) == [("input", 1), ("input", 16), ("inverter", 16)], nets
    assert all(n["virtual"] for n in nets), nets

    # A shared module is reached both directly and through a gate. The loads behind
    # its port exceed the cap, so buffering only in the caller cannot satisfy it.
    for mode, enable, direct, gates in (("auto", "if (en[i])", 5, 9), ("false", "", 33, 1)):
        nets = clock_nets(mapper, "shared-" + mode, mode, f"""module lane(input clk, input [3:0] en, input [31:0] d, output reg [31:0] q);
  for (genvar i = 0; i < 4; i = i + 1)
    always @(posedge clk) {enable} q[8*i+:8] <= d[8*i+:8];
endmodule
module top(input clk, input [7:0] en, input [63:0] d, output [63:0] q);
  reg en_l;
  always @* if (!clk) en_l <= en[7];
  wire gclk = clk & en_l;
  lane a(clk, en[3:0], d[31:0], q[31:0]);
  lane b(gclk, en[7:4], d[63:32], q[63:32]);
endmodule
""")
        assert [(n["kind"], n["loads"]) for n in nets if n["virtual"]] == [("input", direct)], nets
        assert sum(n["kind"] == "icg" for n in nets) == gates, nets
        assert any(n["kind"] == "buffer" for n in nets), nets
        assert all(n["loads"] <= n["limit"] == 3 for n in nets if not n["virtual"]), nets

    # One load per leaf, eight behind the shared wrapper. Exercise both directions.
    nested = """module bit_ff(input clk, d, output reg q);
  always @(posedge clk) q <= d;
endmodule
module bank(input clk, input [7:0] d, output [7:0] q);
  for (genvar i = 0; i < 8; i = i + 1) bit_ff u(clk, d[i], q[i]);
endmodule
module top(input clk, en, input [15:0] d, output [15:0] q);
  reg en_l;
  always @* if (!clk) en_l <= en;
  wire gclk = clk & en_l;
  bank a(clk, d[7:0], q[7:0]);
  bank b(gclk, d[15:8], q[15:8]);
endmodule
"""
    for mode, cap, ideal in (("auto", 3, ("input", 9)), ("true", 0, ("icg", 8))):
        nets = clock_nets(mapper, "nested-" + mode, mode, nested, cap)
        assert [(n["kind"], n["loads"]) for n in nets if n["virtual"]] == [ideal], nets
        assert any(n["kind"] == "buffer" for n in nets), nets
        assert all(n["loads"] <= n["limit"] == 3 for n in nets if not n["virtual"]), nets
