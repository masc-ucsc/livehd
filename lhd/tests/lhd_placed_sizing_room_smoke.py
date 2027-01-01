#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The sizing steps after the global route (lhd/placed_sizing.hpp) use only sites that its density check leaves, also on a small die, with
registers of two rows, beside estimated memories and before the clock tree is there."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"]) / "sizing_room"
root.mkdir()
data = Path("tech/lhdfake2n/sized").absolute()
lhd = str(Path("lhd/lhd").absolute())

logic, plain, memory = root / "dut.v", root / "plain.v", root / "mem.v"
logic.write_text("""module dut(input clk, input rst_n, input [15:0] a, input [15:0] b, input [3:0] s, output reg [16:0] y, output [95:0] m);
  reg [15:0] ra, rb, rc;
  reg [3:0] rs;
  assign m = {rc, rc ^ {16{rs[0]}}, rc & ra, rc | rb, ra, rb};
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
      ra <= 0; rb <= 0; rs <= 0; rc <= 0; y <= 0;
    end else begin
      ra <= a; rb <= b; rs <= s;
      rc <= rs[0] ? ra : rs[1] ? rb : rs[2] ? (ra & rb) : (ra ^ rb);
      y <= (rs[3] ? ra : rc) + rb;
    end
endmodule
""")
plain.write_text(logic.read_text().replace("[95:0] m", "[15:0] m").replace("{rc, rc ^ {16{rs[0]}}, rc & ra, rc | rb, ra, rb}", "rc"))
memory.write_text("""module dut(input clk, input we, input [5:0] wa, input [5:0] ra, input [15:0] d, input [15:0] k, output reg [15:0] q, output reg [15:0] m);
  reg [15:0] ram [0:63];
  reg [15:0] dr;
  reg [5:0] rr, wr;
  reg wer;
  wire [15:0] o = ram[rr];
  always @(posedge clk) begin
    dr <= (d ^ {k[7:0], k[15:8]}) + k; rr <= ra + {k[2:0], k[5:3]}; wr <= wa ^ k[5:0]; wer <= we & ~(&k[3:0]);
    if (wer) ram[wr] <= dr;
    q <= (o + k) ^ {o[3:0], o[15:4]};
    m <= (dr * 3) + (o & k);
  end
endmodule
""")
weak = root / "weak_registers.lib"  # the weakest registers drive less than the loads need
weak.write_text(re.sub(r"(cell *\(FD\w*_X1\).*?max_capacitance : )[\d.]+", r"\g<1>0.005", (data / "cells.lib").read_text(), flags=re.S))


def run(name, *options, design=logic, liberty=data / "cells.lib", rows="wireframe.lef", period=.35, load=.12):
    """Of the last steps: what they did, by step. The global route has to pass after them."""
    sdc, result = root / f"{name}.sdc", root / f"{name}.json"
    sdc.write_text(f"create_clock -name clk -period {period} [get_ports clk]\nset_load {load} [get_ports m*]\n")
    settings = (f"synth.liberty={liberty}", f"synth.lef={data}/wireframe.tech.lef,{data}/{rows}", "synth.rcx_rules=", f"synth.sdc={sdc}",
                "synth.place=true", "synth.place.grid.density=8", "synth.place.iterations=80", *options)
    p = subprocess.run([lhd, "synth", design, "--top", "dut", "-q", "--workdir", root / name, "--result-json", result,
                        *(x for option in settings for x in ("--set", option))], capture_output=True, text=True, timeout=250, cwd=root)
    value = json.loads(result.read_text())
    assert p.returncode == 0, (name, p.returncode, value.get("error"), p.stderr[-3000:])
    placed = value["qor"]["place"]
    assert placed["global_route"]["verdict"] == "passed", (name, placed["global_route"])
    return {step["step"]: step for step in placed["sizing"]}


def die(edge):
    return f"synth.place.die=0,0,{edge},{edge}"


def small(name, *options, load=.12):
    """Not every driver finds the sites to grow. Those that do stay."""
    limits = run(name, "synth.route=true", "synth.clock.tree=true", "synth.place.meet_limits=50", *options, load=load)["meet_limits"]
    assert limits["accepted"] and 0 < limits["returned"] < limits["upsized"], (name, limits)
    assert limits["violations_after"] <= limits["violations_before"], (name, limits)


def late_clock():
    small("late_clock", die(5.62), "synth.clock.tree.after_gr=true", load=.16)


def real_buffers():
    # Leave fewer free sites than the requested growth.
    small("real_buffers", die(6.02), "synth.place.virtual_buffers=false")


def shared_windows():
    # The destination and the old site share some full windows. Moving
    # within those windows uses no additional area there. At this size
    # the local moves make room for all the requested growth.
    limits = run("shared_windows", "synth.route=true", "synth.clock.tree=true", "synth.place.meet_limits=50",
                 die(6.05), "synth.place.virtual_buffers=false")["meet_limits"]
    assert limits["accepted"] and limits["upsized"] > 0 and limits["returned"] == 0, limits
    assert limits["violations_after"] <= limits["violations_before"], limits
    assert limits["wns_after_ps"] >= limits["wns_before_ps"], limits


def tall_registers():
    """The sites of such a register do not count twice."""
    # Hold the initial register strengths fixed for the row accounting check.
    limits = run("tall_registers", "synth.route=true", "synth.clock.tree=true", "synth.place.meet_limits=50", "synth.timing.local_sizing=false", die(8), design=plain, liberty=weak,
                 rows="wireframe_dual.lef", period=.25, load=.022)["meet_limits"]
    assert limits["accepted"] and limits["registers"] > 0 and limits["returned"] == 0, limits


def beside_memory():
    """The technology has no master for this memory, so the placement estimates one."""
    steps = run("beside_memory", "synth.memory=macro", "synth.place.meet_limits=50", "synth.place.recover_area=10", design=memory,
                period=.12, load=.02)
    assert steps["meet_limits"]["accepted"] and steps["recover_area"]["accepted"] and steps["recover_area"]["downsized"] > 0, steps


with ThreadPoolExecutor() as pool:
    for case in [pool.submit(f) for f in (late_clock, real_buffers, shared_windows, tall_registers, beside_memory)]:
        case.result()

print("ok")
