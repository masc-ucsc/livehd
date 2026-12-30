#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Learn on a legal cell placement, retain its outcome, and reuse it on a subsequent route."""
import json
import math
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
clock = root / "top.sdc"
clock.write_text("create_clock -name clk -period 1 [get_ports clk]\n")
core = root / "core.v"
core.write_text("""module core(input clk, input [7:0] a, b, output reg [8:0] y);
  reg [7:0] ra, rb;
  always @(posedge clk) begin
    ra <= a;
    rb <= b;
    y <= ra + rb;
  end
endmodule
""")


def bank_source(name, width, write_data):
    source = root / f"{name}.v"
    source.write_text(f"""module {name}(input clk, input [5:0] addr, input [7:0] we, input [{width - 1}:0] d, output reg [7:0] q);
  wire [7:0] out [0:7];
  generate for (genvar b = 0; b < 8; b = b + 1) begin : chunk
    reg [7:0] mem [0:63];
    reg [7:0] rd;
    always @(posedge clk) begin
      if (we[b]) mem[addr] <= {write_data};
      rd <= mem[addr];
    end
    assign out[b] = rd;
  end endgenerate
  always @(posedge clk) q <= out[addr[2:0]];
endmodule
""")
    return source


single = root / "single.v"
single.write_text("""module single(input clk, input [5:0] addr, input we, input [7:0] d, output reg [7:0] q);
  reg [7:0] mem [0:63];
  reg [7:0] read;
  always @(posedge clk) begin
    if (we) mem[addr] <= d;
    read <= mem[addr];
    q <= read ^ d;
  end
endmodule
""")
bank = bank_source("bank", 8, "d")
pairbus = bank_source("pairbus", 32, "d[8*(b/2)+:8]")


def run(work, *settings, source=core, until=False, reject=False, watchdog=False):
    result = root / "result.json"
    args = ["lhd/lhd", "synth", source, "--top", source.stem, "--result-json", result, "-q"]
    if work:
        args += ["--workdir", work]
    if until:
        args += ["--until", "global_router"]
    fp = [] if any(s.startswith("synth.place.fp=") for s in settings) else ["synth.place.fp=false"]
    legalize = [] if any(s.startswith("synth.place.legalize=") for s in settings) else ["synth.place.legalize=true"]
    lef = [] if any(s.startswith("synth.lef=") for s in settings) else [f"synth.lef={tech}/wireframe.tech.lef,{tech}/wireframe.lef"]
    for option in (f"synth.liberty={tech}/cells.lib", *lef,
                   "synth.rcx_rules=", f"synth.sdc={clock}", "synth.place=true", *legalize,
                   "synth.place.grid.density=8", "synth.place.iterations=80", "synth.place.io_iterations=20",
                   "synth.place.utilization=0.25", *fp, "synth.place.io_resynth=0",
                   "synth.place.legroute.plan.tile_rounds=1", *settings):
        args += ["--set", option]
    p = subprocess.run(args, text=True, capture_output=True)
    if watchdog:
        assert p.returncode == 124 and "placement watchdog fired" in p.stderr, (p.returncode, p.stderr[-2000:])
        assert "placement learning" in p.stderr, p.stderr[-2000:]
        assert not (work / "place_lessons.json").exists()
        return
    data = json.loads(result.read_text())
    if reject:
        assert p.returncode and data["error"]["class"] == "usage", (settings, data.get("error"))
        assert settings[-1].split("=")[0] in data["error"]["message"], data["error"]
        return
    assert p.returncode == 0, (work, settings, data.get("error"), p.stderr[-2000:])
    return data


def check(work, limit):
    profile = json.loads((work / "place_lessons.json").read_text())
    assert profile["schema_version"] == 1
    runs = profile["runs"]
    latest = runs[-1]
    assert "budget_seconds" not in latest
    trials = latest["trials"]
    assert 2 <= len(trials) <= limit and trials[0]["name"] == "control", latest
    assert latest["identity"] and latest["seconds"] > 0 and latest["outcome"]["candidate"] == latest["selected"], latest
    legal = [t for t in trials if t["stage"] in ("legalized", "global_route")]
    assert len(legal) >= 2 and legal[0] == trials[0], trials
    assert latest["selected"] in {t["name"] for t in legal}, latest
    routed = [t for t in trials if t["stage"] == "global_route"]
    assert len(routed) <= 2 and not any("route_error" in t for t in trials), trials
    if routed:
        assert routed[0] == trials[0] and latest["selected"] in {t["name"] for t in routed}, trials
    for t in legal:
        assert 0 < t["gp_limit"] <= latest["iterations"], t
        assert t["seconds"] >= 0 and math.isfinite(t["hpwl_um"]) and t["hpwl_um"] > 0, t
        assert math.isclose(t["delta_hpwl_um"], t["hpwl_um"] - trials[0]["hpwl_um"], abs_tol=1e-6), t
        if t["stage"] == "global_route":
            assert t["name"] != "repeat" and (t["comparable"] or t["name"] == "control") and t["capacity"]["model"] == "real", t
            assert 0 <= t["route_seconds"] <= t["seconds"], t
            assert 0 < t["net_pops_limit"] <= 2000 and t["route_rounds_limit"] <= 2, t
        else:
            assert "capacity" not in t and "route_seconds" not in t, t
    return runs


for invalid in ("trials=1", "trials=5", "iterations=0", "iterations=10001", "seconds=30"):
    run(root / "invalid", "synth.place.learn." + invalid, reject=True)

# A scratch run still explores by default. Only a named
# workdir exposes a journal for later invocations.
scratch = run(None)
assert "pass.place.learn" in scratch["recipe"] and scratch["qor"]["place"]["cells_legalized"]
assert any(step.startswith("pass.place.learn.trials=2.selected=") for step in scratch["recipe"])
assert "place_lessons.json" not in str(scratch["outputs"])

# Force a small trial set on the adder. Stop before detailed routing to
# exercise reuse independently of a completed physical-cache generation.
work = root / "routed"
lessons = work / "place_lessons.json"
settings = ("synth.route=true", "synth.place.learn.trials=2", "synth.place.learn.iterations=40")
cold = run(work, *settings, until=True)
assert "pass.place.learn" in cold["recipe"] and "detail_router.route" not in cold["recipe"], cold["recipe"]
assert cold["qor"]["place"]["global_route"]["verdict"] == "passed"
first = check(work, 2)
assert len(first) == 1 and first[0]["iterations"] == 40
assert first[0]["outcome"]["global_route"]["verdict"] == "passed"
direct = work / "synth/place"
start = json.loads((direct / "learned_seed.json").read_text())
assert start["flops"] == first[0]["seed_components"] > 0 and start["quadratic_rounds"] == 5, start
assert start["movable_macros"] == start["fixed_macros"] == 0 and start["fixed_ios"] == first[0]["fixed_ios"]
assert not (direct / "macro").exists()
saved = lessons.read_bytes()
warm = run(work, *settings, until=True)
assert "pass.place.learn.reuse" in warm["recipe"], warm["recipe"]
assert "pass.place.learn.trials=0.selected=" + first[0]["selected"] in warm["recipe"]
assert warm["qor"]["place"]["global_route"]["verdict"] == "passed"
assert "route" not in first[0]["outcome"] and "detail_router.route" not in warm["recipe"]
assert lessons.read_bytes() == saved
# Removing explicit trial limits still uses the measured choice.
automatic = run(work, "synth.route=true", "synth.place.watchdog_s=0", until=True)
assert "pass.place.learn.reuse" in automatic["recipe"] and lessons.read_bytes() == saved
ignored = run(work, *settings, "synth.place.learn=off", until=True)
assert not any(step.startswith("pass.place.learn") for step in ignored["recipe"]), ignored["recipe"]
assert lessons.read_bytes() == saved

# Explicit measurement retains both observations.
run(work, *settings, "synth.place.learn=on", until=True)
again = check(work, 2)
assert len(again) == 2 and again[0] == first[0], again
# A timing edit invalidates reuse even when the SDC path did not change.
clock.write_text("create_clock -name clk -period 2 [get_ports clk]\n")
edited = run(work, *settings, until=True)
assert "pass.place.learn" in edited["recipe"], edited["recipe"]
assert check(work, 2)[-1]["identity"] != again[-1]["identity"]
# A nonincremental measurement discards prior observations.
run(work, *settings, "synth.place.learn=on", "lhd.incremental=false", until=True)
assert len(check(work, 2)) == 1

# The learned pins stay fixed in production. With the router's own legalization they must be on its LEF tracks.
handoff = run(root / "handoff", "synth.route=true", "synth.place.legalize=false", f"synth.lef={tech}/tech.lef,{tech}/cells.lef")
assert "pass.place.learn" in handoff["recipe"], handoff["recipe"]
assert handoff["qor"]["place"]["route"]["unrouted"] == 0, handoff["qor"]["place"]["route"]

# Do not accept a purported winner without its completed observation.
partial = root / "partial"
partial.mkdir()
incomplete = json.loads(saved)
del incomplete["runs"][0]["outcome"]
(partial / "place_lessons.json").write_text(json.dumps(incomplete))
resumed = run(partial, *settings, until=True)
assert "pass.place.learn" in resumed["recipe"] and len(check(partial, 2)) == 2

# Pinned defaults are still explicit. No cell alternatives remain.
pinned = root / "pinned"
manual = run(pinned, "synth.place.learn.trials=4", "synth.place.quadratic_seed_rounds=5",
             "synth.place.initial_density_weight=0.01")
assert "pass.place.learn" not in manual["recipe"] and not (pinned / "place_lessons.json").exists()
disabled = root / "disabled"
run(disabled, "synth.place.learn.trials=0")
assert not (disabled / "place_lessons.json").exists()
# A changed watchdog must leave the cold comparison and placement unchanged.
def comparison(work, watchdog, jobs):
    result = run(work, "synth.place.learn.trials=4", f"synth.place.watchdog_s={watchdog}", f"lhd.jobs={jobs}")
    latest = check(work, 4)[-1]
    assert len(latest["trials"]) == 4, latest
    assert 1 <= latest["peak_batch"] <= jobs, latest
    measures = [{k: v for k, v in t.items() if not k.endswith("seconds")} for t in latest["trials"]]
    return measures, latest["selected"], result["qor"]["place"]["hpwl_um"]


serial = comparison(root / "off", 0, 1)
assert serial == comparison(root / "guarded", 3600, 1)
assert serial == comparison(root / "parallel", 3600, 4)
run(root / "stalled", "synth.place.watchdog_s=0.000000001", watchdog=True)

# The same eight independent SRAMs share all write bits. A second solve
# fixing the ordinary positions serves as a control for bank reordering.
memory = ("synth.memory=sram", "synth.memory.max_bits=257", "synth.place.halo=0.5", "synth.place.legroute=false")
# A sole SRAM receives its legal location in the short probe. Its flops feed
# the full cell GP directly, with no separate production macro stage.
one = root / "one"
run(one, *memory, "synth.place.learn.trials=2", source=single, until=True)
single_lesson = check(one, 2)[-1]
direct = one / "synth/place"
seed = json.loads((direct / "learned_seed.json").read_text())
assert seed["fixed_macros"] == 1 and seed["movable_macros"] == 0, seed
assert seed["flops"] > 0 and seed["quadratic_rounds"] == 5 and len(single_lesson["outcome"]["macros"]) == 1
assert not (direct / "macro").exists()
assert seed["fixed_ios"] == single_lesson["fixed_ios"]
# Its trials move the pins together with the memory. The router must reach those pins as well.
routed = run(root / "single_routed", *memory[:3], "synth.route=true", "synth.place.legalize=false", "synth.place.learn.trials=2",
             f"synth.lef={tech}/tech.lef,{tech}/cells.lef", source=single)
assert "pass.place.learn" in routed["recipe"], routed["recipe"]
assert routed["qor"]["place"]["route"]["unrouted"] == 0, routed["qor"]["place"]["route"]
# No named workdir or explicit budget is necessary to activate learning.
fresh = run(None, *memory, source=bank)
assert "pass.place.learn" in fresh["recipe"] and fresh["qor"]["place"]["cells_legalized"]
macros = root / "macros"
placed = run(macros, *memory, source=bank, until=True)["qor"]["place"]
assert placed["cells_legalized"] and placed["hard_macro_area_um2"] > 0
observed = check(macros, 4)[-1]
assert len(observed["sinks"]) == 8 and all(len(bit) == 8 for bit in observed["sinks"])
assert len(observed["outcome"]["macros"]) == len(observed["colors"]) == 8
assert observed["bank_key"] and len(observed["banks"]) == len(observed["sources"]) == 8, observed
assert len(observed["trials"]) == observed["limit"] == 4
plans = {t["name"]: t for t in observed["trials"]}
assert list(plans) == ["control", "fixed", "bank", "repeat"], observed
for name in ("fixed", "bank"):
    assert len(plans[name]["requested"]) == len(plans[name]["macros"]) == 8, plans[name]
    assert plans[name]["requested"] == plans[name]["macros"], plans[name]
    assert plans[name]["span_um"] > 0, plans[name]
assert plans["fixed"]["requested"] == plans["control"]["macros"]
assert plans["bank"]["channel"] and plans["bank"]["tracks"] >= plans["bank"]["demand"] > 0, plans["bank"]
assert plans["repeat"]["seed"] == plans["control"]["seed"] + 1
assert observed["wire_margin"] >= abs(plans["repeat"]["hpwl_um"] / plans["control"]["hpwl_um"] - 1)
assert not list(macros.rglob(".learn-*"))
before = (macros / "place_lessons.json").read_bytes()
replay = run(macros, *memory, "synth.place.learn.iterations=40", source=bank, until=True)
assert "pass.place.learn.reuse" in replay["recipe"], replay["recipe"]
assert (macros / "place_lessons.json").read_bytes() == before
assert replay["qor"]["place"]["hpwl_um"] == placed["hpwl_um"], observed


def pin_frame(path):
    # Final placement restores the original terminal status after fixing the handoff.
    pins = path.read_text().split("\nPINS ", 1)[1].split("\nEND PINS", 1)[0]
    return {line.replace("+ FIXED ", "+ PLACED ") for line in pins.splitlines()[1:]}


def origins(poses):
    return {p["name"]: (p["x_um"], p["y_um"]) for p in poses}


def check_macro_def(path, poses):
    lines = path.read_text().splitlines()
    dbu = int(next(line for line in lines if line.startswith("UNITS DISTANCE MICRONS")).split()[3])
    expected = {p["name"]: (p["master"], p["x_um"], p["y_um"], p["orientation"]) for p in poses}
    actual = {}
    for line in lines:
        if line == "END COMPONENTS":
            break
        if line.startswith("- "):
            fields = line.split()
            if fields[1] in expected:
                actual[fields[1]] = (fields[2], int(fields[6]) / dbu, int(fields[7]) / dbu, fields[9])
    assert actual == expected, (path, actual, expected)


# Four distinct write buses feed two banks each. Swapping slots can shorten
# the bus spans, then the macros must be free to move during GP.
for limit in (4, 2):
    pairs = root / f"pairs-{limit}"
    budget = () if limit == 4 else ("synth.place.learn.trials=2", "synth.place.learn.iterations=40")
    run(pairs, *memory, *budget, "synth.place.gp_seed=1", "synth.place.macro.start_def=true", source=pairbus, until=True)
    measured = check(pairs, limit)[-1]
    trials = measured["trials"]
    assert len(trials) == measured["limit"] == limit
    if limit == 2:
        assert measured["iterations"] == 40
    expected = ["control", "fixed", "bank", "bank-movable"] if limit == 4 else ["control", "bank-movable"]
    assert [t["name"] for t in trials] == expected, trials
    movable = trials[-1]
    assert movable["stage"] == "legalized" and movable["span_um"] > 0, movable
    control = origins(trials[0]["macros"])
    start = origins(movable["requested"])
    end = origins(movable["macros"])
    assert len(control) == 8 and control.keys() == start.keys() == end.keys()
    assert sorted(start.values()) == sorted(control.values()) and start != control, movable
    assert end != start, movable
    winner = next(t for t in trials if t["name"] == measured["selected"])
    place = pairs / "synth/place"
    # The candidate's poses initialize a fresh macro solve. Only the
    # production result is fixed for the downstream cell stage.
    start = place / "macro/start.def"
    check_macro_def(start, winner["macros"])
    seed = json.loads((place / "macro/learned_seed.json").read_text())
    assert seed["fixed_macros"] == 0 and seed["movable_macros"] == 8 and seed["flops"] > 0, seed
    assert seed["quadratic_rounds"] == 5 and seed["fixed_ios"] == 55
    assert origins(winner["macros"]) != origins(measured["outcome"]["macros"])
    learned = pairs / "selected.def"
    learned.write_text(measured["seed_def"])
    # Snapshot nets have temporary names. Row legalization picks flop orientations.
    assert pin_frame(learned) == pin_frame(place / "macro/fixed.def")
    def movable_starts(path):
        cells = path.read_text().split("COMPONENTS ", 1)[1].split("END COMPONENTS")[0].splitlines()[1:]
        return {tuple(line.split()[:9]) for line in cells if "+ PLACED" in line}
    seed_cells = movable_starts(learned)
    assert len(seed_cells) == seed["flops"] + 8 and seed_cells <= movable_starts(start)
    for frame in ("macro/out.def", "macro/fixed.def", "out.def"):
        check_macro_def(place / frame, measured["outcome"]["macros"])
    pins = pin_frame(place / "macro/fixed.def")
    assert len(pins) == 55 and pins == pin_frame(place / "macro/out.def") == pin_frame(place / "out.def")
    if limit == 4:
        # A different trial limit must not change a compatible starting pose.
        journal = (pairs / "place_lessons.json").read_bytes()
        warm = run(pairs, *memory, "synth.place.learn.iterations=40", "synth.place.gp_seed=1", "synth.place.macro.start_def=true", source=pairbus, until=True)
        assert "pass.place.learn.trials=0.selected=" + winner["name"] in warm["recipe"]
        assert journal == (pairs / "place_lessons.json").read_bytes()
        check_macro_def(place / "out.def", measured["outcome"]["macros"])

# Reuse the partition and all validated contacts, including on a warm run.
chunks = root / "chunks"
multi = (*memory, "synth.place.learn.trials=2", "synth.place.fp=auto", "synth.place.chunk.target=2")
run(chunks, *multi, source=pairbus, until=True)
plan = check(chunks, 2)[-1]
assert len(plan["chunk_trials"]) == 2 and any(c["trials"] == 2 for c in plan["chunk_trials"])


def contacts(record):
    return [(c["id"], c["box_dbu"], c["ports"]) for c in record["chunks"]]


def check_chunk_def(path, record):
    # The fixture has one logic color, a tie group and named memories.
    # Use the actual master sizes and the original members, independent
    # of where GP or a legalizer placed the center of each cell.
    data = path.read_text()
    dbu = int(data.split("UNITS DISTANCE MICRONS ")[1].split()[0])
    sizes = {}
    for line in (tech / "wireframe.lef").read_text().splitlines():
        if line.startswith("MACRO "):
            master = line.split()[1]
        elif line.startswith("  SIZE "):
            fields = line.split()
            sizes[master] = (round(float(fields[1]) * dbu), round(float(fields[3]) * dbu))
    owners = {}
    for chunk in record["chunks"]:
        for m in chunk["members"]:
            key = m["id"] if m["macro"] or m["id"] == "__ties" else "logic"
            assert key not in owners
            owners[key] = chunk["box_dbu"]
            if m["macro"]:
                x0, y0, x1, y1 = m["footprint_dbu"]
                sizes[key] = x1 - x0, y1 - y0
    objects = data.split("COMPONENTS ", 1)[1].split("END COMPONENTS")[0].splitlines()[1:]
    assert len(objects) == sum(m["cells"] for c in record["chunks"] for m in c["members"])
    for line in objects:
        fields = line.split()
        name, master = fields[1:3]
        x, y = map(int, fields[6:8])
        key = name if name in owners else "__ties" if name.startswith("__place_tie") else "logic"
        xl, yl, xh, yh = owners[key]
        w, h = sizes[name if name in owners else master]
        if fields[9] in ("E", "W", "FE", "FW"):
            w, h = h, w
        assert xl <= x and x + w <= xh and yl <= y and y + h <= yh, (path, name, x, y, w, h, owners[key])


expected = contacts(json.loads(plan["chunk_plan"]))
assert len(expected) == 2 and all(c[2] for c in expected)
for attempt in range(2):
    if attempt:
        warm = run(chunks, *multi, source=pairbus, until=True)
        assert "pass.place.learn.reuse" in warm["recipe"]
    path = chunks / "synth/place/macro"
    assert json.loads((path / "chunk_refinement.json").read_text())["learned_ports_restored"]
    current = next(r for r in json.loads((path / "fp_chunks.json").read_text()) if "chunks" in r)
    assert contacts(current) == expected
    check_chunk_def(path / "out.def", current)
    check_chunk_def(path.parent / "out.def", current)
    # The next operation can be a separate route chunk command.
    frame = (path.parent / "out.def").read_text()
    assert {line.split()[1] for line in frame.splitlines() if line.startswith("TRACKS ")} == {"X", "Y"}

ordinary = root / "chunks-off"
run(ordinary, *multi, "synth.place.learn=off", source=pairbus, until=True)
path = ordinary / "synth/place"
current = next(r for r in json.loads((path / "macro/fp_chunks.json").read_text()) if "chunks" in r)
check_chunk_def(path / "out.def", current)


# Only the control and a competitive challenger pay for bounded routing.
# The production capacity verdict stays separate from those searches.
channel = root / "channel"
gr = run(channel, *memory[:-1], "synth.place.learn.trials=3", source=bank, until=True)
record = check(channel, 3)[-1]
assert {t["name"] for t in record["trials"]} == {"control", "fixed", "bank"}
assert record["trials"][0]["stage"] == "global_route", record
assert any(t["stage"] == "legalized" for t in record["trials"][1:]), record
assert record["outcome"]["global_route"]["verdict"] == gr["qor"]["place"]["global_route"]["verdict"]
assert "detail_router.route" not in gr["recipe"]
manual = root / "manual"
run(manual, *memory, "synth.place.macro.arrangement_search=false", source=bank)
assert not (manual / "place_lessons.json").exists()
