# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The `sized` library: Verilog and Liberty agree, and a gated, reset design maps and places on it."""

import json
import os
import re
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/sized")


def run(label, *args):
    report = root / f"{label}.json"
    proc = subprocess.run(
        ["lhd/lhd", *map(str, args), "--workdir", root / label, "--result-json", report, "-q"], check=False, text=True, capture_output=True
    )
    assert proc.returncode == 0, (label, proc.stderr[-1500:], report.read_text()[-1500:] if report.exists() else "")
    return json.loads(report.read_text())


def prove(label, impl, ref, top, *library):
    lec = run(label, "lec", "--impl", f"verilog:{impl}", "--ref", f"verilog:{ref}", "--top", top, "--set", "formal.effort=proof", *library)["lec"]
    assert lec["verdict"] == "proven-full", (label, lec)


run("gensim", "pass", "liberty", "gensim", tech / "cells.lib", "--emit-dir", f"lg:{root}/cells")
library = ["--lib", f"lg:{root}/cells"]

# One instance of each combinational function: its Verilog model against its Liberty function.
text = (tech / "cells.v").read_text()
models = {m[1]: m for m in re.finditer(r"module (\w+)_X2\(([^)]*)\);.*?endmodule", text, re.S) if "reg IQ" not in m[0]}
assert len(models) == 76, len(models)
ports, body = ["input [8:0] a"], []
for name, model in models.items():
    pins = []
    for i, port in enumerate(model[2].split(", ")):
        kind, pin = port.split()
        if kind == "output":
            ports.append(f"output {name}_{pin}")
        pins.append(f".{pin}({f'{name}_{pin}' if kind == 'output' else f'a[{i}]'})")
    body.append(f"  {name}_X2 i_{name}({', '.join(pins)});")
instances = "\n".join([f"module all({', '.join(ports)});", *body, "endmodule", ""])
(root / "instances.v").write_text(instances)
# Both sides see --lib. Give the independent Verilog models and their instances distinct module names.
reference = "\n".join(m[0] for m in models.values()) + "\n" + instances
(root / "models.v").write_text(re.sub(r"\b(\w+_X2)\b", r"ref_\1", reference))
prove("functions", root / "instances.v", root / "models.v", "all", *library)

(root / "design.v").write_text("""module sized_top(input clk, input rst_n, input en, input [7:0] a, input [7:0] b, output reg [7:0] y, output reg z);
  reg held;
  always @* if (!clk) held = en;
  wire gated = clk & held;
  reg [7:0] x;
  always @(posedge gated or negedge rst_n) if (!rst_n) x <= 0; else x <= a;
  always @(posedge clk) begin y <= x + b; z <= x == b; end
endmodule
""")
(root / "design.sdc").write_text("create_clock -period 0.07 [get_ports clk]\n")
# Check the mapped strengths and legal pin geometry on one roomy floorplan.
# Searching for the smallest routable area repeats the whole synthesis.
result = run(
    "synth", "synth", root / "design.v", "--top", "sized_top", "--emit", f"verilog:{root}/net.v",
    "--set", f"synth.liberty={tech}/cells.lib", "--set", f"synth.sdc={root}/design.sdc",
    "--set", f"synth.lef={tech}/tech.lef,{tech}/cells.lef", "--set", "synth.rcx_rules=",
    "--set", "synth.place=true", "--set", "synth.place.legalize=true", "--set", "synth.route.io_layers=M4:M5",
    "--set", "synth.place.utilization=0.40", "--set", "synth.place.area_restarts=0",
)  # fmt: skip
layout = (root / "synth/synth/place/out.def").read_text()
ports = layout.split("PINS 28 ;")[1].split("END PINS")[0]
rectangles = re.findall(r"\+ LAYER (M[45]) \( (-?\d+) (-?\d+) \) \( (\d+) (\d+) \)", ports)
assert len(rectangles) == 28, ports
for layer, xl, yl, xh, yh in rectangles:
    size = int(xh) - int(xl), int(yh) - int(yl)
    assert size == ((100, 24) if layer == "M4" else (24, 100)), (layer, size)
net = (root / "net.v").read_text()
used = set(re.findall(r"\b([A-Z]\w*)_X(\d+)", net))
assert any(name in ("CG", "CGT") for name, _ in used), used
assert any(name == "FDR" for name, _ in used), used
assert len({strength for _, strength in used}) > 2, used
assert result["qor"]["sta"]["designs"][0]["max_delay"] > 0
prove("mapped", root / "net.v", root / "design.v", "sized_top", *library)


def route_wireframe(label, top, view, *settings):
    placed = run(
        label, "synth", root / f"{top}.v", "--top", top,
        "--set", f"synth.liberty={tech}/cells.lib", "--set", f"synth.sdc={root}/wireframe.sdc",
        "--set", f"synth.lef={tech}/wireframe.tech.lef,{tech}/{view}.lef", "--set", "synth.rcx_rules=",
        "--set", "synth.place=true", "--set", "synth.place.utilization=0.40", "--set", "synth.route=true",
        *(arg for setting in settings for arg in ("--set", setting)),
    )["qor"]["place"]  # fmt: skip
    assert placed["global_route"]["verdict"] == "passed", label
    route = placed["route"]
    assert route["complete"] and not route["unrouted"] and not route["findings"], route
    return placed


(root / "wireframe.sdc").write_text("create_clock -period 1.0 [get_ports clk]\n")
# Route the same netlist with single-row and folded flops. Both D and K
# need a usable escape, including when the row beneath the XOR is flipped.
(root / "lane.v").write_text("""module lane(input clk, input a, input b, output q);
  wire d;
  XOR2_X1 logic_gate(.A(a), .B(b), .Y(d));
  FD_X1 storage(.D(d), .K(clk), .Q(q));
endmodule
""")
for view in ("wireframe", "wireframe_dual"):
    lane = route_wireframe(view, "lane", view, "synth.input_mapped=true", "compile.slang.liberty_cells=true")
    routed = Path(lane["route"]["routed_def"]).read_text()
    assert " storage FD_X1 " in routed and "( logic_gate Y ) ( storage D )" in routed, routed

# Macro placement moves pins around corners and the final stage can freeze
# those positions. Exercise automatic layer selection on both edge directions.
(root / "bank.v").write_text("""module bank(input clk, input [7:0] a, input we, input [7:0] d, output reg [7:0] q);
  reg [7:0] mem [0:255];
  always @(posedge clk) begin
    if (we) mem[a] <= d;
    q <= mem[a];
  end
endmodule
""")
bank = route_wireframe(
    "bank", "bank", "wireframe_dual",
    "synth.memory=sram", "synth.memory.inverters_per_bit=0.75",
    "synth.place.iterations=20", "synth.place.macro.arrangement_search=false",
)  # fmt: skip
assert bank["hard_macro_area_um2"] > 0
