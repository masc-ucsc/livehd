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
tech = Path("inou/lefdef/tests/data")
rtl = root / "m.v"
rtl.write_text("""module m(input clk, input [2:0] a,b,c, input [3:0] d, input we, output [3:0] y,z,
input [8:0] ra, wa, input [15:0] wd, output reg [15:0] q);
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
         f"synth.liberty={tech}/sky130hd.lib", f"synth.lef={tech}/sky130hd.tlef,{tech}/sky130hd.lef",
         f"synth.sdc={sdc}", "synth.memory=sram", "synth.place=true",
         "synth.place.policy.fast=true", "synth.place.iterations=60", "synth.place.grid.density=8",
         "synth.place.macro.arrangement_search=false", "synth.place.macro.measure=true", "synth.place.legalize=true", "synth.place.legroute=false"]


def placement(group):
    work = root / ("group" if group else "floating")
    args = ["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--stats", "-d", "ware-macro"]
    for flag in flags:
        args.extend(["--set", flag])
    if group:
        args.extend(["--set", "synth.place.macro.ware_rf=true"])
    run = subprocess.run(args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    assert run.returncode == 0, run.stderr
    assert bool(re.search(r"2 RF blocks, [1-9]\d+ cells, [1-9]\d+ internal nets", run.stderr)) == group, run.stderr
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
    assert ("temporary_rf_macros" in alignment) == group
    return place, alignment


def read(path):
    rows = components(path)
    units, _ = next(rows)
    cells = {(name, master): (x, y) for name, master, x, y, _ in rows}
    sram = next((key, xy) for key, xy in cells.items() if key[0] == "big")
    return units, sram, {key: xy for key, xy in cells.items() if key[0].startswith(("data._", "other._"))}


control, _ = placement(False)
place, alignment = placement(True)
units, sram, packed = read(place / "macro/out.def")
_, held, released = read(place / "out.def")
assert sram == held
assert packed.keys() == released.keys() == read(control / "out.def")[2].keys()
assert sum("._mem[" in name for name, master in packed) == 64
masters = read_lef([tech / "sky130hd.lef", place.parent / "sram.lef"])
(_, master), (x, y) = sram
w, h, _ = masters[master]
rects = [(x, y, x + round(w * units), y + round(h * units))]
rf = alignment["temporary_rf_macros"]
assert {b["name"] for b in rf} == {"data", "other"}
for key in ("class", "snap_class"):
    assert rf[0][key] == rf[1][key] >= 0
for box in rf:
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
               for key, (x, y) in packed.items() if key[0].startswith(bank + "._mem[")}
    assert len(motions) > 1, (bank, motions)

for a, b in combinations(rects, 2):
    assert a[2] <= b[0] or b[2] <= a[0] or a[3] <= b[1] or b[3] <= a[1], (a, b)
