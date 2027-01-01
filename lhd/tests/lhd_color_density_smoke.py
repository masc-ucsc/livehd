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
mode = sys.argv[1]
homes = 2 if mode == "replan" else 1
# The first eight stages need far more wires than the others, so that there is something to move between the colors.
source.write_text("""module mixer(input clk, input [31:0] d, output reg [31:0] q);
  reg [31:0] a,b,c;
  always @(posedge clk) begin
    a <= d ^ {q[6:0],q[31:7]};
    b <= a + q;
    c <= {b[15:0],b[31:16]} ^ a;
    q <= c + a;
  end
endmodule
module chain(input clk, input [31:0] d, output reg [31:0] q);
  reg [31:0] r [0:11];
  always @(posedge clk) begin
    r[0] <= d;
    for (int i=1; i<12; i=i+1) r[i] <= r[i-1] ^ {r[i-1][30:0],r[i-1][31]};
    q <= r[11];
  end
endmodule
module clusters(input clk, input [31:0] d, output [31:0] q);
  wire [31:0] links [0:STAGES];
  assign links[0]=d;
  for (genvar i=0; i<STAGES; i=i+1) begin : S
    if (i<8) mixer piece(clk, links[i],links[i+1]);
    else chain piece(clk, links[i],links[i+1]);
  end
  assign q=links[STAGES];
endmodule
""".replace("STAGES", "14" if mode == "replan" else "11"))
result = root / "result.json"
# Whether an area transfer wins such a short placement follows the rounding of the build. In local mode, take the
# first core and length of the global placement where it does.
cases = {"replan": [("0.25", 80)], "auto": [("0.30", 80)], "sample": [("0.30", 80)],
         "local": [("0.25", 120), ("0.25", 100), ("0.25", 80), ("0.35", 100), ("0.30", 100), ("0.40", 80)]}[mode]
for number, (utilization, iterations) in enumerate(cases):
    work = root / f"work{number}"
    args = ["lhd/lhd", "synth", source, "--top", "clusters", "--result-json", result, "-q",
            "--workdir", work, "--until", "global_router"]
    for option in (f"synth.liberty={tech}/cells.lib", f"synth.lef={tech}/wireframe.tech.lef,{tech}/wireframe.lef",
                   "synth.rcx_rules=", f"synth.sdc={clock}", "synth.place=true", "synth.place.legalize=true",
                   "synth.place.grid.density=8", f"synth.place.iterations={iterations}", "synth.place.io_iterations=20",
                   f"synth.place.utilization={utilization}", "synth.place.fp=auto", "synth.place.io_resynth=0",
                   "synth.place.legroute.plan.tile_rounds=1", f"synth.place.learn.trials={4 if mode == 'auto' else 2}",
                   f"synth.place.learn.iterations={iterations}", "synth.place.resynth=false", "synth.place.wl_resynth=false",
                   "synth.place.macro.arrangement_search.margin_pct=0.1",
                   f"synth.place.learn.color_density={mode}"):
        args += ["--set", option]
    if mode == "replan":
        args += ["--set", "synth.place.chunk.target=2"]
    if mode == "sample":
        args += ["--set", "synth.route=true"]
    if mode == "auto":  # a tenth of the tracks, for a core that may not grow
        args += ["--set", "synth.route=true", "--set", "synth.place.legroute.real_share=0.1", "--set", "synth.place.allow_increase_area=false",
                 "--set", "synth.place.quadratic_seed_rounds=5"]
    lessons = work / "place_lessons.json"
    subprocess.run(args, check=True)
    run = json.loads(lessons.read_text())["runs"][-1]
    if mode != "local" or run["selected"] == "color-density":
        break
if mode == "auto":
    # Without room every kind of trial gets its turn, and the one that lacks least wins, whatever its kind.
    def lack(t):
        return [max(0, t["capacity"][key] - int(share * t["occupied_gcells"])) for key, share in (("overflow_tracks", 0.01), ("density_full_gcells", 0.05))]
    trials = {t["name"]: t for t in run["trials"]}
    assert list(trials) == ["control", "fine", "color-density", "reseed"] and not any(t["room"] for t in trials.values()), run
    assert trials["fine"]["density_bins"] == 2 * trials["control"]["density_bins"] and trials["reseed"]["seed"] != trials["control"]["seed"], run
    assert all(t["planned_buffers"] > 0 for t in trials.values()), run  # the short route counts the repeaters of the long wires
    assert run["selected"] == min(trials, key=lambda name: lack(trials[name])), {name: lack(t) for name, t in trials.items()}
    # Had its route passed, the next run would repeat the winner with the grid and the seed of that trial.
    hpwl = json.loads(result.read_text())["qor"]["place"]["hpwl_um"]
    journal = json.loads(lessons.read_text())
    journal["runs"][-1]["outcome"]["global_route"]["verdict"] = "passed"
    lessons.write_text(json.dumps(journal))
    (work / "place_difficulties.json").unlink()  # it changes the options of a run after a failed one
    subprocess.run(args, check=True)
    repeated = json.loads(result.read_text())
    assert "pass.place.learn.reuse" in repeated["recipe"] and repeated["qor"]["place"]["hpwl_um"] == hpwl, (repeated["recipe"], hpwl)
    sys.exit()
if mode == "sample":
    control = run["trials"][0]
    colors = run["color_density"]
    assert 0 < control["sample_tiles"] <= control["sample_cells"] < sum(c["cells"] for c in colors)
    assert sum(c["sample_cells"] for c in colors) == control["sample_cells"]
    assert all(0 < c["sample_cells"] <= min(c["cells"], 64) for c in colors)
    assert all(0 <= x <= .05 for x in run["density_step_by_chunk"].values())
    assert 1 <= len(run["trials"]) <= 2
    if any(run["density_step_by_chunk"].values()):
        trial = run["trials"][1]
        assert trial["name"] == "color-density" and trial["sample_cells"] == control["sample_cells"], trial
        assert set(trial["color_pressure"]) == {c["id"] for c in colors}
        assert sum(c["changed_colors"] for c in trial["chunk_boxes"]) > 0
    sys.exit()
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
    hpwl = json.loads(result.read_text())["qor"]["place"]["hpwl_um"]
    for cold in (True, False):
        if not cold:
            subprocess.run(args, check=True)
            repeated = json.loads(result.read_text())
            assert "pass.place.learn.reuse" in repeated["recipe"] and repeated["qor"]["place"]["hpwl_um"] == hpwl, (repeated["recipe"], hpwl)
            assert lessons.read_bytes() == saved
        plan = json.loads((work / "synth/place/fp_chunks.json").read_text())[0]
        targets = {x["id"]: x["density"] for x in plan["chunks"][0]["members"] if x["density_source"] == "learned"}
        assert targets == trial["density_targets"]

    # Only the touched color loses its starting target. The control uses
    # matching densities before comparing further changes on the new inputs.
    source.write_text(source.read_text().replace("links[0]=d", "links[0]={d[30:0],d[31]}"))
    subprocess.run(args, check=True)
    before, after = json.loads(lessons.read_text())["runs"]
    assert before == run and len(after["trials"]) == 2
    by_key = {x["key"]: x["target"] for x in colors}
    starts = {x["key"]: x["density"] for x in after["density_start"]}
    matches = 0
    for x in after["color_density"]:
        if x["key"] in by_key:
            assert x["prior"] == by_key[x["key"]]
            assert x["base"] == starts[x["key"]] == x["prior"]
            matches += 1
        else:
            assert "prior" not in x
            assert x["key"] not in starts
    assert 0 < matches < len(colors)
    hpwl = json.loads(result.read_text())["qor"]["place"]["hpwl_um"]
    subprocess.run(args, check=True)
    repeated = json.loads(result.read_text())
    assert "pass.place.learn.reuse" in repeated["recipe"] and repeated["qor"]["place"]["hpwl_um"] == hpwl
