#!/usr/bin/env python3
"""Place initialized registers and compare with an explicit asynchronous reset."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, "lhd/tests")
from sky130_fixture import DATA, part_library

root = Path(os.environ["TEST_TMPDIR"])
lib, lef = part_library(root, "dual", "sky130hd_dfbbp_1")
sdc = root / "clock.sdc"
sdc.write_text("create_clock -name clk -period 10 [get_ports clk]\n")
rtl = root / "dut.v"
ports = """module dut(input clk, por, rst, input [3:0] d, output [3:0] q, output reg r, u);
always @(posedge clk or posedge rst) if (rst) r <= 0; else r <= d[0];
always @(posedge clk) u <= d[1];
"""
rtl.write_text("""module pair(input clk, input [1:0] d, output reg [1:0] q);
initial q = 2'b10;
always @(posedge clk) q <= d;
endmodule
""" + ports + """pair lo(clk, d[1:0], q[1:0]);
pair hi(clk, d[3:2], q[3:2]);
endmodule
""")


def run(name, *args, fail=False):
    report = root / f"{name}.json"
    p = subprocess.run(["lhd/lhd", *args, "--workdir", root / name, "--result-json", report, "-q"],
                       text=True, capture_output=True)
    assert report.exists(), (name, p.stderr[-1200:])
    result = json.loads(report.read_text())
    assert bool(p.returncode) == fail, (name, result.get("error"), p.stderr[-1200:])
    return result


def synth(name, *options, plain=False, fail=False):
    cells, macros = (DATA / "sky130hd.lib", DATA / "sky130hd.lef") if plain else (lib, lef)
    settings = [f"liberty={cells}", f"lef={DATA}/sky130hd.tlef,{macros}", "rcx_rules=", f"sdc={sdc}",
                "place=true", "place.iterations=60", "place.grid.density=8", "place.utilization=0.3", *options]
    return run(name, "synth", rtl, "--top", "dut", "--emit", f"verilog:{root}/{name}.v",
               *(arg for k in settings for arg in ("--set", "synth." + k)), fail=fail)


mapper = sys.argv[1]
if mapper == "errors":
    error = synth("default", fail=True)["error"]
    assert "power-on initialization" in error["message"] and "synth.power_on_reset" in error["hint"], error
    for bad in ("absent", "d", "u", "!"):
        error = synth("bad_" + bad, "power_on_reset=" + bad, fail=True)["error"]
        assert "one-bit input" in error["message"], error
    error = synth("drop", "power_on_reset=por", "drop_init=true", fail=True)["error"]
    assert "drop_init" in error["message"], error
    error = synth("plain", "power_on_reset=por", plain=True, fail=True)["error"]
    assert "no physical clock sink" in error["message"], error
    sys.exit(0)

run("models", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells")
# Reuse the workdir to check invalidation on a change of reset polarity.
for edge, signal in (("posedge", "por"), ("negedge", "!por")):
    ref = root / f"{edge}.v"
    ref.write_text(ports.replace("output [", "output reg [") + f"""always @(posedge clk or {edge} por)
  if ({signal}) q <= 4'b1010;
  else q <= d;
endmodule
""")

    synth(mapper, "mapper=" + mapper, "power_on_reset=" + signal)
    proof = run(f"check_{mapper}_{edge}", "lec", "--top", "dut", "--impl", f"verilog:{root}/{mapper}.v",
                "--ref", f"verilog:{ref}", "--lib", f"lg:{root}/cells", "--set", "formal.effort=proof")["lec"]
    assert proof["verdict"] == "proven-full" or (
        proof["verdict"] == "proven-bounded" and proof["bound"] >= 2
    ), proof
