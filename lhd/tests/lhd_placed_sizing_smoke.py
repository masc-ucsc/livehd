#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A placed run starts from the netlist of a synthesis-only run, with its buffers, and sizes that netlist again for the wires of
the placement (lhd/placed_sizing.hpp). The library is compressed, as many are."""
import gzip
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"]) / "placed_sizing"
root.mkdir()
data = Path("tech/lhdfake2n/base").absolute()
lhd = str(Path("lhd/lhd").absolute())
source, sdc, cells = root / "dut.v", root / "dut.sdc", root / "cells.lib.gz"
cells.write_bytes(gzip.compress((data / "cells.lib").read_bytes(), 1))
source.write_text("""module dut(input clk, input rst_n, input [15:0] a, input [15:0] b, input [3:0] s, output reg [16:0] y, output [15:0] m);
  reg [15:0] ra, rb, rc;
  reg [3:0] rs;
  assign m = rc;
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
sdc.write_text("create_clock -name clk -period 0.15 [get_ports clk]\n")  # met, with some slack


def synth(name, *options, work=None, design=source):
    """The recipe, the report of the design and what the placement did with the buffers."""
    work, result = work or root / name, root / f"{name}.json"
    p = subprocess.run([lhd, "synth", design, "--top", "dut", "-q", "--workdir", work, "--result-json", result,
                        *(x for option in (f"synth.liberty={cells}", f"synth.lef={data}/tech.lef,{data}/cells.lef", "synth.rcx_rules=",
                                           f"synth.sdc={sdc}", *options) for x in ("--set", option))],
                       capture_output=True, text=True, timeout=200, cwd=root)
    assert p.returncode == 0, (name, p.returncode, p.stderr[-3000:])
    value = json.loads(result.read_text())
    place = work / "synth/place"
    cleanup = [json.loads(line) for line in (place / "buffer_cleanup.jsonl").read_text().splitlines()] if place.exists() else []
    return value["recipe"], value["qor"], cleanup[-1] if cleanup else {}


def mapping(recipe):
    """The steps that make the netlist, from the first fanout trees to the last check."""
    steps = [step for step in recipe if step.startswith("synth.")]
    first = next(i for i, step in enumerate(steps) if step.startswith("synth.tmap.fanout"))
    last = max(i for i, step in enumerate(steps) if step.startswith("synth.fanout.check"))
    return steps[first:last + 1]


placed = ("synth.place=true", "synth.place.grid.density=8", "synth.place.iterations=80")
alone, *_ = synth("alone")
recipe, qor, cleanup = synth("placed", *placed)
assert mapping(recipe) == mapping(alone), (mapping(recipe), mapping(alone))
assert cleanup["kept"] > 0 and cleanup["removed"] == cleanup["virtual_trees"] == 0, cleanup

# The estimate that synthesis worked with is checked against the placement.
estimate = json.loads((root / "placed/synth/place/wire_ledger.json").read_text())["synthesis_estimate"]
assert estimate["nets"] > 100 and estimate["placed_um"] > 0 and sum(row["nets"] for row in estimate["by_fanout"]) == estimate["nets"], estimate

# At a clock that is met, the slack that the real wires leave pays for area.
rounds = qor["place"]["sizing"]
assert "final_plan.size" in recipe and rounds and rounds[0]["accepted"], (recipe, rounds)
assert rounds[0]["area_after"] < rounds[0]["area_before"] and all(r["wns_after_ps"] >= 0 for r in rounds if r["accepted"]), rounds
assert qor["sta"]["designs"][0]["wns"] >= 0, qor["sta"]

# The final solve moved cells once more, so they are sized once more. What that solve found out about the routing stays.
assert qor["place"]["legroute"]["moved_cells"] > 0 and "real_capacity" in qor["place"]["legroute"], qor["place"]["legroute"]
assert recipe.index("final_plan.size") < recipe.index("global_router.size"), recipe
steps = [r["step"] for r in rounds]
assert set(steps) == {"size", "final_size"} and steps == sorted(steps, reverse=True), rounds

# The netlist can also be saved first and placed later.
_, later, saved = synth("later", *placed, "synth.input_mapped=true", design=f"lg:{root}/alone/synth/net")
assert saved["kept"] == cleanup["kept"] and saved["removed"] == 0, (saved, cleanup)
assert [later["sta"]["designs"][0][key] for key in ("wns", "area")] == [qor["sta"]["designs"][0][key] for key in ("wns", "area")], later["sta"]

# Nothing changed: the placement comes back with its sizes.
_, same, _ = synth("same", *placed, work=root / "placed")
assert same["place"]["reused_final_state"] and same["place"]["sizing"] == rounds, same["place"]
assert same["sta"]["designs"] == qor["sta"]["designs"], (same["sta"], qor["sta"])

# Another placement of the same design takes the netlist from the last run.
again, _, kept = synth("seed", *placed, "synth.place.gp_seed=2", work=root / "placed")
taken = [step for step in again if step.startswith("synth.backsynth.carried=")]
assert len(taken) == 1 and taken[0].endswith(".cells=0.fresh=0") and kept == cleanup, (again, kept, cleanup)

# The buffers can also stay a model, or go.
_, _, virtual = synth("virtual", *placed, "synth.place.virtual_data_buffers.realize=false")
assert virtual["kept"] == 0, virtual
_, _, stripped = synth("stripped", *placed, "synth.place.buffer_cleanup=true")
assert stripped["kept"] == 0 and stripped["removed"] > 0, stripped
print("ok")
