# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Group only during macro planning. Every bit must be free in final placement."""

from itertools import combinations
import json
import os
from pathlib import Path
import re
import subprocess

from memory_map import components
from wire_fit import read_lef

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
rtl = root / "m.v"
rtl.write_text("""module m(input clk, input [2:0] a,b,c, input [3:0] d, input we, output [3:0] y,z,
input [8:0] ra, wa, input [15:0] wd, output reg [15:0] q, input [15:0] lhs, rhs, output [16:0] sum);
  assign sum = lhs + rhs;
  reg [3:0] data [0:7], other [0:7];
  reg [15:0] big [0:511];
  always @(posedge clk) begin
    if(we) begin data[a]<=d; other[b]<=d; big[wa]<=wd; end
    q<=big[ra];
  end
  assign y=data[b]; assign z=other[c];
endmodule
""")
sdc = root / "m.sdc"
sdc.write_text("create_clock -name clk -period 10 [get_ports clk]\n")
flags = ["synth.mapper=bsyn", "synth.backsynth.rounds=0", "synth.covers=false", "synth.ware.direct=smallest",
         f"synth.liberty={tech}/cells.lib", "synth.rcx_rules=", f"synth.lef={tech}/tech.lef,{tech}/cells.lef",
         f"synth.sdc={sdc}", "synth.memory=sram", "synth.place=true",
         "synth.place.policy.fast=true", "synth.place.iterations=60", "synth.place.grid.density=8",
         "synth.place.macro.arrangement_search=false", "synth.place.macro.measure=true", "synth.place.legalize=true", "synth.place.legroute=false"]


def placement(kinds=None):
    work = root / ("default" if kinds is None else kinds.replace(",", "_") or "floating")
    selected = ("memory", "add") if kinds in (None, "all") else kinds.split(",")
    banks = 2 if "memory" in selected else 0
    adds = int("add" in selected)
    args = ["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--stats", "-d", "ware-macro"]
    for flag in flags:
        args.extend(["--set", flag])
    if kinds is not None:
        args.extend(["--set", f"synth.place.macro.ware_as_macro={kinds}"])
    run = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if kinds == "unknown":
        assert run.returncode and "invalid synth.place.macro.ware_as_macro" in run.stdout
        return
    assert run.returncode == 0, run.stderr
    if banks or adds:
        assert re.search(rf"{banks} RF blocks, {adds} adders, [1-9]\d+ cells, [1-9]\d+ internal nets", run.stderr), run.stderr
    place = work / "synth/place"
    flow = json.loads((place / "flow.json").read_text())
    assert flow["mode"] == "macro-cells" and flow["fixed_macros"] == 1, flow
    seed = json.loads((place / "restart_seed.json").read_text())
    assert seed["coordinates_only"] and seed["reused_movable_cells"] > 64 and not seed["new_movable_cells"], seed
    assert json.loads((place / "qor.json").read_text())["legal"]
    screen = json.loads((place / "macro/macro_handoff.json").read_text())
    assert screen["die_area_um2"] > 0 and screen["frequency_status"] == "available", screen
    assert abs(1e6 / screen["frequency_mhz"] - (10000 - screen["wns_ps"])) < 1e-3, screen
    alignment = json.loads((place / "macro/alignment.json").read_text())
    assert alignment["snap"] and alignment["cell_legalization_s"] == 0
    assert ("temporary_ware_macros" in alignment) == bool(banks or adds)
    blocks = alignment.get("temporary_ware_macros", [])
    assert len(blocks) == banks + adds
    assert sum(b["name"].startswith("_g_add_") for b in blocks) == adds
    assert all(b["halo"] == 0 for b in blocks)
    return place, alignment


def read(path):
    rows = components(path)
    units, _ = next(rows)
    cells = {(name, master): (x, y) for name, master, x, y, _ in rows}
    sram = next((key, xy) for key, xy in cells.items() if key[0] == "big")
    return units, sram, {key: xy for key, xy in cells.items() if key[0].startswith(("data._", "other._", "_g_add_"))}


placement("unknown")
control, _ = placement("")
_, memory_alignment = placement("memory")
assert {b["name"] for b in memory_alignment["temporary_ware_macros"]} == {"data", "other"}
placement("add")
place, alignment = placement()
for kinds in ("all", "memory,add"):
    _, explicit = placement(kinds)
    assert {b["name"] for b in explicit["temporary_ware_macros"]} == {b["name"] for b in alignment["temporary_ware_macros"]}
units, sram, packed = read(place / "macro/out.def")
_, held, released = read(place / "out.def")
assert sram == held
# Grouping adds and loses no cell. The buffers behind the inputs are left out: the sizing on each placement keeps or
# removes them by the wires of that placement.
kept = [{key for key in cells if "._g_input_" not in key[0]} for cells in (packed, released, read(control / "out.def")[2])]
assert kept[0] == kept[1] == kept[2]
assert sum("._mem[" in name for name, master in packed) == 64
masters = read_lef([tech / "cells.lef", place.parent / "sram.lef"])
(_, master), (x, y) = sram
w, h, _ = masters[master]
rects = [(x, y, x + round(w * units), y + round(h * units))]
blocks = alignment["temporary_ware_macros"]
rf = [b for b in blocks if not b["name"].startswith("_g_add_")]
assert {b["name"] for b in rf} == {"data", "other"}
for key in ("class", "snap_class"):
    assert rf[0][key] == rf[1][key] >= 0
for box in blocks:
    assert box["halo"] == 0
    bank = box["name"]
    x, y, w, h = (round(box[k] * units) for k in ("x", "y", "width", "height"))
    rects.append((x, y, x + w, y + h))
    # All members, including decode and mux gates, form gapless shelves in
    # the macro seed. A rigid translation cannot explain their final pose.
    shelves = {}
    for (name, master), (cx, cy) in packed.items():
        if name.startswith(bank + "."):
            assert cy + round(masters[master][1] * units) <= y + h
            shelves.setdefault(cy, []).append((cx, round(masters[master][0] * units)))
    assert len(shelves) > 1
    assert min(shelves) == y
    for row in shelves.values():
        row.sort()
        assert row[0][0] == x and sum(row[-1]) <= x + w
        assert all(x + width == following[0] for (x, width), following in zip(row, row[1:])), row
    motions = {(x - released[key][0], y - released[key][1])
               for key, (x, y) in packed.items() if key[0].startswith(bank + ("." if bank.startswith("_g_add_") else "._mem["))}
    assert len(motions) > 1, (bank, motions)

for a, b in combinations(rects, 2):
    assert a[2] <= b[0] or b[2] <= a[0] or a[3] <= b[1] or b[3] <= a[1], (a, b)
