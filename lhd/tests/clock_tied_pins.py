#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A memory whose second clock is not used: its clock pins and a data input
beside them are tied low by one cell. That net belongs to no clock tree."""

import json
import os
import re
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")


def arc(kind, clock="CK"):
    scalar = lambda value: f'(scalar) {{ values("{value}"); }}'
    if kind == "rising_edge":
        tables = [f"{edge} {scalar(0.1)}" for edge in ("cell_rise", "cell_fall")]
        tables += [f"{edge} {scalar(0.01)}" for edge in ("rise_transition", "fall_transition")]
    else:
        tables = [f"{edge} {scalar(0.02 if kind == 'setup_rising' else 0)}" for edge in ("rise_constraint", "fall_constraint")]
    return f'timing() {{ related_pin : "{clock}"; timing_type : {kind}; {" ".join(tables)} }}\n'


def bus(name, kind, body):
    return f"bus({name}) {{ bus_type : {kind}; {body} }}\n"


clocks = ["CT0", "CT1"]
kinds = "".join(
    f"type({name}) {{ base_type : array; data_type : bit; bit_width : {bits}; bit_from : {bits - 1}; bit_to : 0; }}\n"
    for name, bits in (("DATA", 2), ("ADDR", 3))
)
inputs = "direction : input; capacitance : 0.001; " + arc("setup_rising") + arc("hold_rising")
output = "direction : output; max_capacitance : 0.05; "
lib = root / "ram.lib"
lib.write_text(
    'library(ram) { time_unit : "1ns"; capacitive_load_unit(1,pf); voltage_unit : "1V"; current_unit : "1mA"; '
    'pulling_resistance_unit : "1kohm";\n'
    + kinds
    + "cell(ram) { area : 9; memory() { type : ram; address_width : 3; word_width : 2; }\n"
    + "".join(f"pin({c}) {{ direction : input; clock : true; capacitance : 0.001; }}\n" for c in ["CK", *clocks])
    + bus("A", "ADDR", inputs)
    + bus("D", "DATA", inputs)
    + "".join(f"pin(Q{c}) {{ {output}{arc('rising_edge', c)} }}\n" for c in clocks)
    + bus("Q", "DATA", output + arc("rising_edge"))
    + "} }\n"
)
pins = ["CK", *clocks, "D[0]", "D[1]", "A[0]", "A[1]", "A[2]", *(f"Q{c}" for c in clocks), "Q[0]", "Q[1]"]
lef = root / "ram.lef"
lef.write_text(
    "VERSION 5.8 ;\nMACRO ram\n CLASS BLOCK ; ORIGIN 0 0 ; SIZE 3.072 BY 3.024 ; SYMMETRY X Y ;\n"
    + "".join(
        f" PIN {pin}\n  DIRECTION {'OUTPUT' if pin[0] == 'Q' else 'INPUT'} ; USE {'CLOCK' if pin[0] == 'C' else 'SIGNAL'} ;\n"
        f"  PORT LAYER M4 ; RECT 0 {0.204 + 0.096 * i:.3f} 0.144 {0.228 + 0.096 * i:.3f} ; END\n END {pin}\n"
        for i, pin in enumerate(pins)
    )
    + " OBS LAYER M1 ; RECT 0.05 0.05 3.0 2.95 ; LAYER M2 ; RECT 0.05 0.05 3.0 2.95 ; END\nEND ram\nEND LIBRARY\n"
)
source = root / "top.v"
source.write_text("""module top(input clk, input [2:0] ain, input din, output reg [1:0] q);
  reg [2:0] a;
  reg d;
  wire [1:0] o;
  always @(posedge clk) begin
    a <= ain;
    d <= din;
    q <= o;
  end
  ram u0(.CK(clk), .CT0(1'b0), .CT1(1'b0), .A(a), .D({1'b0, d}), .Q(o));
endmodule
""")
sdc = root / "clock.sdc"
sdc.write_text("create_clock -name clk -period 1.0 [get_ports clk]\n")
options = (
    f"synth.liberty={tech}/cells.lib,{lib}",
    f"synth.lef={tech}/tech.lef,{tech}/cells.lef,{lef}",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    "synth.place=true",
    "synth.place.iterations=60",
    "synth.place.grid.density=8",
    "synth.clock.tree=true",
    "lhd.jobs=1",
)
report = root / "synth.json"
command = ["lhd/lhd", "synth", source, "--top", "top", "--workdir", root / "work", "--emit-dir", f"def:{root}/def", "--result-json", report, "-q"]
run = subprocess.run([*command, *(word for option in options for word in ("--set", option))], text=True, capture_output=True)
assert run.returncode == 0, (json.loads(report.read_text()).get("error"), run.stderr[-2000:])

nets = {}
for net in re.search(r"^NETS.*?^END NETS", (root / "def/out.def").read_text(), re.M | re.S)[0].split(";"):
    loads = re.findall(r"\(\s*(\S+)\s+(\S+)\s*\)", net)
    nets |= {pin: loads for cell, pin in loads if cell == "u0"}
tie = nets["CT0"]
assert {pin for cell, pin in tie if cell == "u0"} == {"CT0", "CT1", "D[1]"}, tie
assert len(tie) == 4 and any(cell.startswith("__place_tie") for cell, _ in tie), tie
assert not any(cell.startswith("__place_tie") for cell, _ in nets["CK"] + nets["D[0]"]), nets
