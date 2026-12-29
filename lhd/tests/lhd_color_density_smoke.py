#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare area allocations built from small connected colors and reuse a winning lesson."""
import json
import math
import os
from pathlib import Path
import subprocess
import sys

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
clock = root / "clusters.sdc"
clock.write_text("create_clock -name clk -period 1 [get_ports clk]\n")
source = root / "clusters.v"
source.write_text("""module mixer(input clk, input [31:0] d, output reg [31:0] q);
  reg [31:0] a,b,c;
  always @(posedge clk) begin
    a <= d ^ {q[6:0],q[31:7]};
    b <= a + q;
    c <= {b[15:0],b[31:16]} ^ a;
    q <= c + a;
  end
endmodule
module clusters(input clk, input [31:0] d, output [31:0] q);
  wire [31:0] links [0:20];
  assign links[0]=d;
  for (genvar i=0; i<20; i=i+1) begin : S
    mixer piece(clk, links[i],links[i+1]);
  end
  assign q=links[20];
endmodule
""")
mode = sys.argv[1]
homes = 2 if mode == "replan" else 1
result = root / "result.json"
# Whether an area transfer wins such a short placement follows the rounding of the build. In local mode, take the
# first core and length of the global placement where it does.
cases = [("0.25", 80)] if mode == "replan" else [("0.35", 120), ("0.50", 120), ("0.30", 120), ("0.45", 130), ("0.40", 120), ("0.30", 80)]
for number, (utilization, iterations) in enumerate(cases):
    work = root / f"work{number}"
    args = ["lhd/lhd", "synth", source, "--top", "clusters", "--result-json", result, "-q",
            "--workdir", work, "--until", "global_router"]
    for option in (f"synth.liberty={tech}/cells.lib", f"synth.lef={tech}/wireframe.tech.lef,{tech}/wireframe.lef",
                   "synth.rcx_rules=", f"synth.sdc={clock}", "synth.place=true", "synth.place.legalize=true",
                   "synth.place.grid.density=8", f"synth.place.iterations={iterations}", "synth.place.io_iterations=20",
                   f"synth.place.utilization={utilization}", "synth.place.fp=auto", "synth.place.io_resynth=0",
                   "synth.place.legroute.plan.tile_rounds=1", "synth.place.learn.trials=2",
                   f"synth.place.learn.iterations={iterations}", "synth.place.resynth=false", "synth.place.wl_resynth=false",
                   f"synth.place.learn.color_density={mode}"):
        args += ["--set", option]
    if mode == "replan":
        args += ["--set", "synth.place.chunk.target=2"]
    lessons = work / "place_lessons.json"
    subprocess.run(args, check=True)
    run = json.loads(lessons.read_text())["runs"][-1]
    if mode == "replan" or run["selected"] == "color-density":
        break
control, trial = run["trials"]
assert control["name"] == "control" and trial["name"] == ("chunk-density" if mode == "replan" else "color-density"), trial
assert control["gp_limit"] == trial["gp_limit"] == iterations
assert run["outcome"]["legal"] and run["outcome"]["cells_legalized"]
assert len(trial["chunk_boxes"]) == homes
assert sum(c["changed_colors"] for c in trial["chunk_boxes"]) > 0
colors = run["color_density"]
groups = {}
for color in colors:
    assert 0 < color["cells"] < 2000
    groups.setdefault(color["group"], []).append(color)
    measured = trial["color_pressure"][color["id"]]
    assert math.isfinite(measured) and measured >= 0
    change = color["base"] / trial["density_targets"][color["id"]] - 1
    assert abs(change) <= 0.05 + 1e-10
    assert ("target" in color) == (run["selected"] == trial["name"])
assert len({c["home"] for c in colors}) == homes
for group in groups.values():
    assert len({c["home"] for c in group}) == 1
    total = sum(c["cells"] for c in group)
    assert total >= 2000 and all(c["group_cells"] == total for c in group)

if mode == "local":
    # This fixture has a winning, routable area transfer. Check the actual
    # production reservations, then repeat with exactly the same input.
    assert run["selected"] == "color-density" and run["outcome"]["global_route"]["verdict"] == "passed"
    saved = lessons.read_bytes()
    for cold in (True, False):
        if not cold:
            subprocess.run(args, check=True)
            assert "pass.place.learn.reuse" in json.loads(result.read_text())["recipe"]
            assert lessons.read_bytes() == saved
        plan = json.loads((work / "synth/place/fp_chunks.json").read_text())[0]
        targets = {x["id"]: x["density"] for x in plan["chunks"][0]["members"] if x["density_source"] == "learned"}
        assert targets == trial["density_targets"]

    # Changing only the input bus invalidates the touched color. Matching
    # neighbors can supply advice but the old coordinates must be remeasured.
    source.write_text(source.read_text().replace("links[0]=d", "links[0]={d[30:0],d[31]}"))
    subprocess.run(args, check=True)
    before, after = json.loads(lessons.read_text())["runs"]
    assert before == run and len(after["trials"]) == 2
    by_key = {x["key"]: x["target"] for x in colors}
    matches = 0
    for x in after["color_density"]:
        if x["key"] in by_key:
            assert x["prior"] == by_key[x["key"]]
            matches += 1
        else:
            assert "prior" not in x
    assert 0 < matches < len(colors)
