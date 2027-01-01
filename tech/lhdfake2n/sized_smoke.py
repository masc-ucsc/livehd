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


def frame(label, top, *settings):
    run(
        label, "synth", root / f"{top}.v", "--top", top, "--until", "fp_plan.frame",
        "--set", f"synth.liberty={tech}/cells.lib", "--set", f"synth.sdc={root}/wireframe.sdc",
        "--set", f"synth.lef={tech}/wireframe.tech.lef,{tech}/wireframe.lef", "--set", "synth.rcx_rules=",
        "--set", "synth.place=true", "--set", "synth.memory=sram",
        "--set", "synth.place.fp=chunks", "--set", "synth.place.final=false", "--set", "synth.place.chunk.run=frames",
        *settings,
    )  # fmt: skip
    return json.loads((root / label / "synth/place/qor.json").read_text())


# A generated frame has no route feedback yet. Test the automatic starting
# point and ensure that a fixed utilization or strip still controls spacing.
(root / "banks.v").write_text("""module banks(input clk, input [7:0] a, input [1:0] we, input [7:0] d, output reg [7:0] q);
  reg [7:0] left [0:255], right [0:255];
  always @(posedge clk) begin
    if (we[0]) left[a] <= d;
    if (we[1]) right[a] <= d;
    q <= left[a] ^ right[a];
  end
endmodule
""")
automatic = frame("array", "banks")
fixed = frame("fixed", "banks", "--set", "synth.place.utilization=0.4")
strip = frame("strip", "banks", "--set", "synth.place.macro.row_strip_tracks=0")
assert abs(automatic["gp_target_density"] - 0.70) < 1e-6
assert fixed["gp_target_density"] < automatic["gp_target_density"] == strip["gp_target_density"]
assert all(automatic["macro_channel"]["x_um"] > q["macro_channel"]["x_um"] for q in (fixed, strip))

# A DEF worker has no RTL array to infer. Its timing and pin geometry
# must come from the parent's generated views, even on a one-worker run.
frame("frames", "bank", "--set", "synth.place.utilization=0.40")
parent = root / "frames"
master = (parent / "synth/sram.txt").read_text().splitlines()[1].split("\t")[0]
proc = subprocess.run(["lhd/lhd", "synth", "chunk", "route", "--workdir", parent], text=True, capture_output=True)
assert proc.returncode == 0, (proc.stdout, proc.stderr)
output = parent / "chunk_route"
summary = json.loads((output / "summary.json").read_text())
assert summary["complete"] and len(summary["chunks"]) == 1, summary
assert f" {master} " in (output / "0/work/synth/route/routed.def").read_text()

# Four equal-width ports give an exact number of data lanes per face.
# Read/modify/write logic can stay near the pins for the same bit.
(root / "lanes.v").write_text("""module lanes(input clk, input [5:0] ra0,ra1,wa0,wa1,
    input [1:0] we, input [31:0] d0,d1, output [31:0] q0,q1);
  reg [31:0] ram [0:63];
  always @(posedge clk) if (we[0]) ram[wa0] <= d0;
  always @(posedge clk) if (we[1]) ram[wa1] <= d1;
  assign q0 = ram[ra0];
  assign q1 = ram[ra1];
endmodule
""")
run(
    "lanes", "synth", root / "lanes.v", "--top", "lanes",
    "--set", f"synth.liberty={tech}/cells.lib", "--set", f"synth.lef={tech}/wireframe.tech.lef,{tech}/wireframe.lef",
    "--set", "synth.rcx_rules=", "--set", "synth.memory=sram", "--set", "synth.memory.require_sram=true",
)  # fmt: skip
lef = (root / "lanes/synth/sram.lef").read_text()
faces = {}
sites = set()
for port, bit, direction, layer, coords in re.findall(
    r"  PIN ((?:wr_din|rd_dout)_\d+)\[(\d+)\]\n    DIRECTION (\w+) ;\n[^;]+;\n[^;]+;\n\s*PORT\s+LAYER (\S+) ;\s+RECT ([0-9. ]+) ;", lef
):
    assert direction == ("INPUT" if port.startswith("wr_") else "OUTPUT")
    rect = tuple(map(float, coords.split()))
    sites.add((layer, rect))
    faces.setdefault(int(bit), []).append((layer, rect[0] == 0, rect[1] == 0))
assert len(sites) == 128 and set(faces) == set(range(32))
assert all(len(ports) == 4 and len(set(ports)) == 1 for ports in faces.values())
