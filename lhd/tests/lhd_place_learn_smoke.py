#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Start a placement from a quick solve that has room for its wires, retain its outcome, and learn from it in later runs."""
import json
import math
import os
from pathlib import Path
import re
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


def run(work, *settings, source=core, start=None, until=False, reject=False, watchdog=False, stops=False):
    result = root / "result.json"
    diagnostics = root / "diagnostics.jsonl"  # -q keeps the warnings off the terminal
    options = {"synth.liberty": tech / "cells.lib", "synth.lef": f"{tech}/wireframe.tech.lef,{tech}/wireframe.lef",
               "synth.rcx_rules": "", "synth.sdc": clock, "synth.place": "true", "synth.place.legalize": "true",
               "synth.place.grid.density": "8", "synth.place.iterations": "80", "synth.place.io_iterations": "20",
               "synth.place.utilization": "0.25", "synth.place.fp": "false", "synth.place.io_resynth": "0",
               "synth.place.legroute.plan.tile_rounds": "1", **dict(s.split("=", 1) for s in settings)}
    args = ["lhd/lhd", "synth", source, "--top", source.stem, "--result-json", result, "-q", "--emit", f"diagnostics:{diagnostics}"]
    if work:
        args += ["--workdir", work]
    if start:
        args += ["--from", start]
    if until:
        args += ["--until", "global_router"]
    for key, value in options.items():
        args += ["--set", f"{key}={value}"]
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
    assert (p.returncode != 0) == stops, (work, settings, data.get("error"), p.stderr[-2000:])
    data["stderr"] = p.stderr
    data["warnings"] = diagnostics.read_text()
    return data


def check(work, limit, names=None):
    profile = json.loads((work / "place_lessons.json").read_text())
    assert profile["schema_version"] == 1
    runs = profile["runs"]
    latest = runs[-1]
    trials = latest["trials"]
    assert 1 <= len(trials) <= limit and trials[0]["name"] == "control", latest
    assert names is None or [t["name"] for t in trials] == names, trials
    assert latest["identity"] and latest["seconds"] > 0 and latest["outcome"]["candidate"] == latest["selected"], latest
    placed = [t for t in trials if t["stage"] in ("placed", "global_route")]
    assert placed[0] == trials[0] and latest["selected"] in {t["name"] for t in placed}, latest
    assert not any("route_error" in t for t in trials), trials
    for t in placed:
        assert 0 < t["gp_limit"] <= latest["iterations"], t
        assert t["seconds"] >= 0 and math.isfinite(t["hpwl_um"]) and t["hpwl_um"] > 0, t
        assert math.isclose(t["delta_hpwl_um"], t["hpwl_um"] - trials[0]["hpwl_um"], abs_tol=1e-6), t
        if t["stage"] == "global_route":
            lack = t["capacity"]
            assert t["name"] != "repeat" and lack["model"] == "real", t
            # Open nets of so short a route, full pins, and a few tracks over and full gcells do not count.
            room = lack["overflow_tracks"] <= 0.01 * t["occupied_gcells"] and lack["density_full_gcells"] <= 0.05 * t["occupied_gcells"]
            assert t["room"] == room, t
            assert 0 <= t["route_seconds"] <= t["seconds"], t
            assert 0 < t["net_pops_limit"] <= 2000 and t["route_rounds_limit"] <= 2, t
        else:
            assert "capacity" not in t and "route_seconds" not in t and "room" not in t, t
    return runs


def comparison(work, *settings, source=core):
    result = run(work, *settings, source=source, until=True)
    latest = check(work, 4)[-1]
    measures = [{k: v for k, v in t.items() if not k.endswith("seconds")} for t in latest["trials"]]
    return measures, latest["selected"], result["qor"]["place"]["hpwl_um"]


tight = ("synth.route=true", "synth.place.legroute.real_share=0.05", "synth.place.allow_increase_area=false")


def check_cells():
    for invalid in ("trials=-1", "trials=5", "iterations=0", "iterations=10001", "work_percent=-1", "seconds=30"):
        run(root / "invalid", "synth.place.learn." + invalid, reject=True)

    # A scratch run still explores by default. Only a named
    # workdir exposes a journal for later invocations.
    scratch = run(None)
    assert "pass.place.learn" in scratch["recipe"] and scratch["qor"]["place"]["cells_legalized"]
    # One quick solve is enough where a router has room for it.
    assert "pass.place.learn.trials=1.selected=control" in scratch["recipe"], scratch["recipe"]
    assert "place_lessons.json" not in str(scratch["outputs"])

    # Stop before detailed routing to exercise reuse independently of a
    # completed physical-cache generation.
    work = root / "routed"
    lessons = work / "place_lessons.json"
    settings = ("synth.route=true", "synth.place.learn.trials=2", "synth.place.learn.iterations=40")
    cold = run(work, *settings, until=True)
    assert "pass.place.learn" in cold["recipe"] and "detail_router.route" not in cold["recipe"], cold["recipe"]
    assert cold["qor"]["place"]["global_route"]["verdict"] == "passed"
    first = check(work, 2, ["control"])
    assert len(first) == 1 and first[0]["iterations"] == 40 and first[0]["kind"] == "cells"
    assert first[0]["outcome"]["global_route"]["verdict"] == "passed"
    assert first[0]["limit"] == 2 and first[0]["estimated_work"]["explicit_trials"]
    direct = work / "synth/place"
    start = json.loads((direct / "learned_seed.json").read_text())
    # From the cells of the quick solve the wires draw the logic to the flops, which stay. From there the full solve spreads them in balance.
    history = json.loads((direct / "gp_history.json").read_text())
    assert start["flops"] > 0 and start["cells"] > 0 and start["quadratic_rounds"] == 5, start
    assert start["flops"] + start["cells"] == first[0]["seed_components"], start
    assert start["movable_macros"] == start["fixed_macros"] == 0 and start["fixed_ios"] == first[0]["fixed_ios"] == 26
    assert history["initial_density_weight"] == 1 and not history["density_weight_seeded"], history["initial_density_weight"]
    assert not (direct / "macro").exists()
    saved = lessons.read_bytes()
    # The next run makes the same start again and measures nothing. Without the explicit limits it still does.
    for limits in (settings, ("synth.route=true", "synth.place.watchdog_s=0")):
        warm = run(work, *limits, until=True)
        assert "pass.place.learn.reuse" in warm["recipe"], warm["recipe"]
        assert "pass.place.learn.trials=1.selected=control" in warm["recipe"], warm["recipe"]
        assert warm["qor"]["place"]["global_route"]["verdict"] == "passed" and "detail_router.route" not in warm["recipe"]
        assert warm["qor"]["place"]["hpwl_um"] == cold["qor"]["place"]["hpwl_um"]
        assert lessons.read_bytes() == saved
    ignored = run(work, *settings, "synth.place.learn=off", until=True)
    assert not any(step.startswith("pass.place.learn") for step in ignored["recipe"]), ignored["recipe"]
    assert lessons.read_bytes() == saved

    # Explicit measurement retains both observations, and removes what a killed one has left.
    (direct / ".learn-killed/control").mkdir(parents=True)
    run(work, *settings, "synth.place.learn=on", until=True)
    again = check(work, 2)
    assert len(again) == 2 and again[0] == first[0], again
    assert not list(work.rglob(".learn-*"))
    # A timing edit invalidates reuse even when the SDC path did not change.
    clock.write_text("create_clock -name clk -period 2 [get_ports clk]\n")
    edited = run(work, *settings, until=True)
    assert "pass.place.learn" in edited["recipe"], edited["recipe"]
    assert check(work, 2)[-1]["identity"] != again[-1]["identity"]
    # A nonincremental measurement discards prior observations.
    run(work, *settings, "synth.place.learn=on", "lhd.incremental=false", until=True)
    assert len(check(work, 2)) == 1

    clock.write_text("create_clock -name clk -period 1 [get_ports clk]\n")

    # The learned pins stay fixed in production. With the router's own legalization they must be on its LEF tracks.
    handoff = run(root / "handoff", "synth.route=true", "synth.place.legalize=false", f"synth.lef={tech}/tech.lef,{tech}/cells.lef")
    assert "pass.place.learn" in handoff["recipe"], handoff["recipe"]
    assert handoff["qor"]["place"]["route"]["unrouted"] == 0, handoff["qor"]["place"]["route"]

    # Do not accept a purported winner without its completed observation.
    def resume(name, change, options=settings):
        folder = root / name
        folder.mkdir()
        journal = json.loads(saved)
        change(journal["runs"][0])
        (folder / "place_lessons.json").write_text(json.dumps(journal))
        result = run(folder, *options, until=True)
        assert "pass.place.learn" in result["recipe"], result["recipe"]
        return folder, check(folder, 2)


    assert len(resume("partial", lambda r: r.pop("outcome"))[1]) == 2


    # A start that led to a placement without a route, or to none, is not used again while there is another one.
    def unrouted(r):
        r["outcome"]["global_route"]["verdict"] = "failed"


    def stopped(r):
        r["outcome"] = {"candidate": "control", "stopped": "the cells do not fit"}


    # Re-measure after a failed production route. A larger budget must keep
    # its evidence and allow the successful retry to seed a later ordinary run.
    extended, (before, after) = resume("extended", unrouted, ("synth.route=true", "synth.place.learn=on", "synth.place.learn.work_percent=250"))
    assert after["identity"] == before["identity"] and after["selected"] == "reseed", after
    assert after["estimated_work"]["percent"] == 250 and after["limit"] > 4 and not after["estimated_work"]["explicit_trials"], after
    assert "pass.place.learn.reuse" in run(extended, *settings, until=True)["recipe"]

    # A subsequent experiment can route but lose timing. The automatic run
    # and a restart of that run must both pick the better earlier measurement.
    lessons_path = extended / "place_lessons.json"
    journal = json.loads(lessons_path.read_text())
    early, late = (r["outcome"]["global_route"] for r in journal["runs"])
    early.update(verdict="passed", wns_ps=-1)
    late.update(verdict="passed", wns_ps=-2)
    lessons_path.write_text(json.dumps(journal))
    for restart in (None, "fp_plan.frame"):
        best = run(extended, *settings, start=restart, until=True)
        assert "pass.place.learn.trials=1.selected=control" in best["recipe"], best["recipe"]

    # A deliberate second search starts from the saved mapping. A later
    # frame checkpoint instead continues the measured placement.
    rerun = root / "extend-mapping"
    refresh_settings = ("synth.route=true", "synth.place.learn=on")
    run(rerun, *refresh_settings, until=True)
    run(rerun, *refresh_settings, "synth.place.learn.work_percent=250", start="fp_plan.boundary_resynth", until=True)
    normal, larger = check(rerun, 1)
    assert normal["identity"] == larger["identity"] and normal["limit"] < larger["limit"], larger
    replay = run(rerun, *refresh_settings, "synth.place.learn.work_percent=250", start="fp_plan.frame", until=True)
    assert "pass.place.learn.reuse" in replay["recipe"] and len(check(rerun, 1)) == 2


    for name, change in (("unrouted", unrouted), ("stopped", stopped)):
        folder, (before, after) = resume(name, change)
        assert after["identity"] == before["identity"]
        assert [t["name"] for t in after["trials"]] == ["control", "reseed"], after
        assert after["trials"][0]["room"] and after["selected"] == "reseed", after
        # The full solve starts from the flops of the selected trial. The placement that failed does not come back.
        assert after["outcome"]["hpwl_um"] != first[0]["outcome"]["hpwl_um"], after["outcome"]
        kept = (folder / "place_lessons.json").read_bytes()
        repeated = run(folder, *settings, until=True)
        assert "pass.place.learn.trials=1.selected=reseed" in repeated["recipe"], repeated["recipe"]
        assert "pass.place.learn.reuse" in repeated["recipe"] and (folder / "place_lessons.json").read_bytes() == kept

    # After an agent has changed an option the outcome could be another one. Another start that has room still goes first.
    adjusted = root / "adjusted"
    adjusted.mkdir()


    def fail_latest(journal):
        unrouted(journal["runs"][-1])
        (adjusted / "place_lessons.json").write_text(json.dumps(journal))


    fail_latest(json.loads(saved))
    record = json.loads((work / "place_difficulties.json").read_text())
    record["adjustments"].append({"status": "active", "source": "agent", "options": {"synth.place.stop_overflow": "0.2"}})
    (adjusted / "place_difficulties.json").write_text(json.dumps(record))
    moved = run(adjusted, *settings, until=True)
    before, after = check(adjusted, 2, ["control", "reseed"])
    assert after["command"] == before["command"] and after["identity"] != before["identity"], after
    assert after["trials"][0]["room"] and after["selected"] == "reseed", after
    # Whoever goes on from the frame of a run asks about its later steps. The placement comes back even when its route has failed.
    fail_latest(json.loads((adjusted / "place_lessons.json").read_text()))
    kept = (adjusted / "place_lessons.json").read_bytes()
    resumed = run(adjusted, *settings, start="fp_plan.frame", until=True)
    assert "pass.place.learn.reuse" in resumed["recipe"], resumed["recipe"]
    assert resumed["qor"]["place"]["hpwl_um"] == moved["qor"]["place"]["hpwl_um"]
    assert (adjusted / "place_lessons.json").read_bytes() == kept

    # Who goes back to the netlist with another option has to learn again, exactly as a new run does.
    varied = root / "varied"
    run(varied, *settings, until=True)
    other = (*settings, "synth.place.density=0.4")
    measured = run(varied, *other, start="fp_plan.boundary_resynth", until=True)
    assert "pass.place.learn.reuse" not in measured["recipe"] and len(check(varied, 2)) == 2, measured["recipe"]
    expected = run(root / "expected", *other, until=True)
    assert measured["qor"]["place"]["hpwl_um"] == expected["qor"]["place"]["hpwl_um"] != cold["qor"]["place"]["hpwl_um"]

    # A file that cannot be written says nothing about the start.
    blocked = root / "blocked"
    obstacle = blocked / "synth/place/learned_seed.json"
    obstacle.mkdir(parents=True)
    broken = run(blocked, *settings, until=True, stops=True)
    assert broken["error"]["class"] == "io", broken["error"]
    assert not json.loads((blocked / "place_lessons.json").read_text())["runs"][-1].get("outcome")
    obstacle.rmdir()
    mended = run(blocked, *settings, until=True)
    assert check(blocked, 2, ["control"])[-1]["selected"] == "control"
    assert mended["qor"]["place"]["hpwl_um"] == cold["qor"]["place"]["hpwl_um"]

    # Without room for the wires learning looks for another start, says what is missing, and leaves its limit alone.
    crowded = run(root / "crowded", *tight, until=True)
    lacking = check(root / "crowded", 4, ["control", "reseed"])[-1]
    assert not any(t["room"] for t in lacking["trials"]) and lacking["outcome"]["global_route"]["verdict"] == "failed", lacking
    assert "none of 2 trial placements has room" in crowded["warnings"], crowded["warnings"][-2000:]
    least = min(lacking["trials"], key=lambda t: t["capacity"]["overflow_tracks"])
    assert lacking["selected"] == least["name"], lacking
    # The next run takes up what the record of difficulties proposes. It is still the same command for learning.
    run(root / "crowded", *tight, until=True)
    before, after = check(root / "crowded", 4)[-2:]
    assert after["command"] == before["command"] and after["identity"] != before["identity"], after
    # A run that ends because its core may not grow again is an outcome too. Without new options the next one takes another start.
    outgrown = root / "outgrown"
    for stop in ("control", "reseed"):
        run(outgrown, *tight[:2], "synth.place.area_restarts=0", until=True, stops=True)
        ended = check(outgrown, 4, ["control", "reseed"])[-1]
        assert ended["selected"] == stop and "larger core" in ended["outcome"]["stopped"], ended
        (outgrown / "place_difficulties.json").unlink()
    # Without fillers in the density grid another seed changes nothing.
    run(root / "unfilled", *tight, "synth.place.virtual_fillers=false", until=True)
    assert not check(root / "unfilled", 4, ["control"])[-1]["trials"][0]["room"]
    # Explicit choices are not up for trial.
    pinned = run(root / "pinned", *tight, "synth.place.gp_seed=1000", until=True)
    assert len(check(root / "pinned", 4, ["control"])[-1]["trials"]) == 1
    disabled = root / "disabled"
    run(disabled, "synth.place.learn.trials=0")
    assert not (disabled / "place_lessons.json").exists()
    run(disabled, "synth.place.learn.work_percent=0")
    assert not (disabled / "place_lessons.json").exists()


    # A changed watchdog must leave the cold comparison and placement unchanged.
    watched = [comparison(root / f"watchdog-{limit}", *tight, f"synth.place.watchdog_s={limit}") for limit in (0, 3600)]
    assert watched[0] == watched[1] and len(watched[0][0]) == 2, watched
    run(root / "stalled", "synth.place.watchdog_s=0.000000001", watchdog=True)


# The cell and macro experiments share inputs only. A direct invocation
# still runs both, with separate run directories for every experiment.
shards = int(os.environ.get("TEST_TOTAL_SHARDS", 1))
assert shards in (1, 2)
if shards > 1:
    Path(os.environ["TEST_SHARD_STATUS_FILE"]).touch()
if int(os.environ.get("TEST_SHARD_INDEX", 0)) == 0:
    check_cells()
    if shards > 1:
        raise SystemExit(0)

memory = ("synth.memory=sram", "synth.memory.max_bits=257", "synth.place.halo_tracks=0.5", "synth.place.legroute=false")
# A sole SRAM receives its legal location in the quick solve. The full solve
# of the cells follows directly, with no separate macro stage.
one = root / "one"
run(one, *memory, source=single, until=True)
single_lesson = check(one, 4, ["control"])[-1]
direct = one / "synth/place"
seed = json.loads((direct / "learned_seed.json").read_text())
assert seed["fixed_macros"] == 1 and seed["movable_macros"] == 0, seed
assert seed["flops"] > 0 and seed["quadratic_rounds"] == 5 and len(single_lesson["outcome"]["macros"]) == 1
assert not (direct / "macro").exists()
assert seed["fixed_ios"] == single_lesson["fixed_ios"]
# The quick solve moves the pins together with the memory. The router must reach those pins as well.
routed = run(root / "single_routed", *memory[:3], "synth.route=true", "synth.place.legalize=false",
             f"synth.lef={tech}/tech.lef,{tech}/cells.lef", source=single)
assert "pass.place.learn" in routed["recipe"], routed["recipe"]
assert routed["qor"]["place"]["route"]["unrouted"] == 0, routed["qor"]["place"]["route"]
# No named workdir or explicit budget is necessary to activate learning.
fresh = run(None, *memory, source=bank)
assert "pass.place.learn" in fresh["recipe"] and fresh["qor"]["place"]["cells_legalized"]
# The same eight independent SRAMs share all write bits. A second solve
# fixing the ordinary positions serves as a control for bank reordering.
macros = root / "macros"
placed = run(macros, *memory, source=bank, until=True)["qor"]["place"]
assert placed["cells_legalized"] and placed["hard_macro_area_um2"] > 0
observed = check(macros, 4)[-1]
assert len(observed["sinks"]) == 8 and all(len(bit) == 8 for bit in observed["sinks"])
assert len(observed["outcome"]["macros"]) == len(observed["colors"]) == 8
assert observed["kind"] == "macros"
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
# Trials that run together measure the same as one after the other.
together, alone = (comparison(root / f"jobs-{jobs}", *memory[:3], f"lhd.jobs={jobs}", source=bank) for jobs in (4, 1))
assert together == alone and len(alone[0]) == 4 and all("room" in t for t in alone[0][:3]), (together, alone)
batches = [check(root / f"jobs-{jobs}", 4)[-1]["peak_batch"] for jobs in (4, 1)]
assert 1 <= batches[0] <= 4 and batches[1] == 1, batches
before = (macros / "place_lessons.json").read_bytes()
replay = run(macros, *memory, "synth.place.learn.iterations=40", source=bank, until=True)
assert "pass.place.learn.reuse" in replay["recipe"], replay["recipe"]
assert (macros / "place_lessons.json").read_bytes() == before
assert replay["qor"]["place"]["hpwl_um"] == placed["hpwl_um"], observed


def pin_frame(path):
    # Final placement restores the original terminal status after fixing the handoff.
    pins = path.read_text().split("\nPINS ", 1)[1].split("\nEND PINS", 1)[0]
    # The final netlist renumbers internal nets. Compare every pin and its full geometry across snapshots.
    return {re.sub(r"\+ NET net_\d+ ", "+ NET ", line.replace("+ FIXED ", "+ PLACED ")) for line in pins.splitlines()[1:]}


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
    # Fix the initial bus trees so the measured slot exchange is reproducible.
    run(pairs, *memory, *budget, "synth.place.gp_seed=1", "synth.place.macro.start_def=true",
        "synth.place.virtual_data_buffers.realize=true", source=pairbus, until=True)
    measured = check(pairs, limit)[-1]
    trials = measured["trials"]
    assert len(trials) == measured["limit"] == limit
    if limit == 2:
        assert measured["iterations"] == 40
    expected = ["control", "fixed", "bank", "bank-movable"] if limit == 4 else ["control", "bank-movable"]
    assert [t["name"] for t in trials] == expected, trials
    movable = trials[-1]
    assert movable["stage"] == "placed" and movable["span_um"] > 0, movable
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
    def cells(path, status):
        lines = path.read_text().split("COMPONENTS ", 1)[1].split("END COMPONENTS")[0].splitlines()[1:]
        return {tuple(word for word in line.split()[:9] if word != status) for line in lines if f"+ {status}" in line}
    # Only the flops and the macros have a start of their own, and the wires pull the logic to them.
    held = cells(learned, "FIXED")
    assert len(held) == seed["flops"] + 8 and seed["cells"] == len(cells(learned, "PLACED")) == 0
    assert held <= cells(start, "PLACED")
    for frame in ("macro/out.def", "macro/fixed.def", "out.def"):
        check_macro_def(place / frame, measured["outcome"]["macros"])
    pins = pin_frame(place / "macro/fixed.def")
    assert len(pins) == 55 and pins == pin_frame(place / "macro/out.def") == pin_frame(place / "out.def")
    if limit == 4:
        # A different trial limit must not change a compatible starting pose.
        journal = (pairs / "place_lessons.json").read_bytes()
        warm = run(pairs, *memory, "synth.place.learn.iterations=40", "synth.place.gp_seed=1", "synth.place.macro.start_def=true",
                   "synth.place.virtual_data_buffers.realize=true", source=pairbus, until=True)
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
    # The plan has all ties as one group, for their area. Each one stands in the home of its loads.
    nets = [re.findall(r"\( (\S+) \S+ \)", line) for line in data.split("\nNETS ", 1)[1].split("END NETS")[0].splitlines()]
    for ends in nets:
        for tie in (e for e in ends if e.startswith("__place_tie")):
            homes = [owners.get(e, owners["logic"]) for e in ends if e != tie and e != "PIN"]
            assert tie not in owners, ends
            if homes and all(h == homes[0] for h in homes) and "PIN" not in ends:
                owners[tie] = homes[0]
    objects = data.split("COMPONENTS ", 1)[1].split("END COMPONENTS")[0].splitlines()[1:]
    assert len(objects) == sum(m["cells"] for c in record["chunks"] for m in c["members"])
    for line in objects:
        fields = line.split()
        name, master = fields[1:3]
        x, y = map(int, fields[6:8])
        key = name if name in owners else "logic"
        if key == "logic" and name.startswith("__place_tie"):
            continue  # its loads are in several homes
        xl, yl, xh, yh = owners[key]
        w, h = sizes[name if name in sizes else master]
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


# Every arrangement has to leave room for the wires.
# The production capacity verdict stays separate from those short routes.
channel = root / "channel"
gr = run(channel, *memory[:-1], "synth.place.learn.trials=3", source=bank, until=True)
record = check(channel, 3)[-1]
assert {t["name"] for t in record["trials"]} == {"control", "fixed", "bank"}
assert all(t["stage"] == "global_route" for t in record["trials"]), record
assert record["outcome"]["global_route"]["verdict"] == gr["qor"]["place"]["global_route"]["verdict"]
assert "detail_router.route" not in gr["recipe"]

# With every macro in its place the macro stage itself is the quick solve, and the cells go on from there.
frame = macros / "fixed.def"
frame.write_text((macros / "synth/place/out.def").read_text())
given = (*memory[:-1], f"synth.place.floorplan={frame}", "synth.route=true")
framed = root / "framed"
fixed = run(framed, *given, source=bank, until=True)
assert "pass.place.learn.trials=1.selected=control" in fixed["recipe"], fixed["recipe"]
lesson = check(framed, 4, ["control"])[-1]
assert lesson["kind"] == "cells" and origins(lesson["outcome"]["macros"]) == origins(observed["outcome"]["macros"])
stage = json.loads((framed / "synth/place/macro/gp_history.json").read_text())
last = json.loads((framed / "synth/place/gp_history.json").read_text())
assert stage["initial_density_weight"] >= 1 and last["initial_density_weight"] == 1 and not last["density_weight_seeded"]
assert "5 quadratic seed rounds before global placement (final stage" in fixed["stderr"]  # as without macros
assert not (framed / "synth/place/learned_seed.json").exists()
again = run(framed, *given, source=bank, until=True)
assert "pass.place.learn.reuse" in again["recipe"] and again["qor"]["place"]["hpwl_um"] == fixed["qor"]["place"]["hpwl_um"]
# However few iterations there are, the quick solve keeps a grid that the solver takes.
brief = root / "brief"
run(brief, *given, "synth.place.iterations=50", source=bank, until=True)
assert check(brief, 4)[-1]["trials"][0]["finest_bins"] == 32
# The stage of the trial that was kept replaces that of the control.
narrow = root / "narrow"
run(narrow, *given, *tight[1:], source=bank, until=True)
kept = check(narrow, 4)[-1]
assert len(kept["trials"]) > 1 and not list(narrow.rglob(".learn-*"))
winner = next(t for t in kept["trials"] if t["name"] == kept["selected"])
stage = json.loads((narrow / "synth/place/macro/gp_history.json").read_text())
assert math.isclose(stage["samples"][-1]["overflow"], winner["gp_overflow"], rel_tol=1e-6), (stage["samples"][-1], winner)

manual = root / "manual"
run(manual, *memory, "synth.place.macro.arrangement_search=false", source=bank)
assert not (manual / "place_lessons.json").exists()
