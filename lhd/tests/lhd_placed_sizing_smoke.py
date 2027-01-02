#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Exercise placement sizing with both explicit early realization and default virtual data trees.
The library is compressed, as many are."""
from concurrent.futures import ThreadPoolExecutor
import gzip
import json
import os
from pathlib import Path
import re
import subprocess
import sys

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
sdc.write_text("create_clock -name clk -period 0.16 [get_ports clk]\n")  # met, with some slack


def synth(name, *options, work=None, design=source, until=None, clock=sdc, extra=(), refused=None):
    """The recipe, the report of the design (not of a run that stops early) and what the placement did with the buffers. Or the run is
    refused, with this word in its message."""
    work, result = work or root / name, root / f"{name}.json"
    p = subprocess.run([lhd, "synth", design, "--top", "dut", "-q", "--workdir", work, "--result-json", result, *(["--until", until] if until else []), *extra,
                        *(x for option in (f"synth.liberty={cells}", f"synth.lef={data}/tech.lef,{data}/cells.lef", "synth.rcx_rules=",
                                           f"synth.sdc={clock}", *options) for x in ("--set", option))],
                       capture_output=True, text=True, timeout=200, cwd=root)
    value = json.loads(result.read_text())
    if refused:
        assert p.returncode != 0 and refused in value["error"]["message"], (name, p.returncode, value)
        return None
    assert p.returncode == 0, (name, p.returncode, p.stderr[-3000:])
    cleanup = work / "synth/place/buffer_cleanup.jsonl"
    cleanup = [json.loads(line) for line in cleanup.read_text().splitlines()] if cleanup.exists() else []
    return value["recipe"], value.get("qor"), cleanup[-1] if cleanup else {}


def mapping(recipe):
    """The steps that make the netlist, from the first fanout trees to the last check."""
    steps = [step for step in recipe if step.startswith("synth.")]
    first = next(i for i, step in enumerate(steps) if step.startswith("synth.tmap.fanout"))
    last = max(i for i, step in enumerate(steps) if step.startswith("synth.fanout.check"))
    return steps[first:last + 1]


# Leave a move for the final solve so the test exercises both sizing stages.
placement = ("synth.place=true", "synth.place.grid.density=8", "synth.place.iterations=40")
# The checks of removal and recovery need real synthesis buffers going into placement.
early = "synth.place.virtual_data_buffers.realize=true"
# Keep the same mapped implementation in both runs. This fanout leaves removable branches.
mapping_options = (early, "synth.ware.direct=false", "synth.fanout.max=12")
placed = (*placement, *mapping_options)
sized_once = ("synth.place.meet_limits=off", "synth.place.recover_area=off")  # these steps have runs of their own below
alone, *_ = synth("alone", *mapping_options)
recipe, qor, cleanup = synth("placed", *placed, *sized_once)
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
assert qor["place"]["timing_driven"], qor["place"]  # the report of the steps before it stays

# The final solve moved cells once more, so they are sized once more. What that solve found out about the routing stays.
assert qor["place"]["legroute"]["moved_cells"] > 0 and "real_capacity" in qor["place"]["legroute"], qor["place"]["legroute"]
assert recipe.index("final_plan.size") < recipe.index("global_router.size"), recipe
steps = [r["step"] for r in rounds]
assert set(steps) == {"size", "final_size"} and steps == sorted(steps, reverse=True), rounds

# The netlist can also be saved first and placed later.
_, later, saved = synth("later", *placed, *sized_once, "synth.input_mapped=true", design=f"lg:{root}/alone/synth/net")
assert saved["kept"] == cleanup["kept"] and saved["removed"] == 0, (saved, cleanup)
assert [later["sta"]["designs"][0][key] for key in ("wns", "area")] == [qor["sta"]["designs"][0][key] for key in ("wns", "area")], later["sta"]

# Nothing changed: the placement comes back with its sizes.
_, same, _ = synth("same", *placed, *sized_once, work=root / "placed")
assert same["place"]["reused_final_state"] and same["place"]["sizing"] == rounds, same["place"]
assert same["sta"]["designs"] == qor["sta"]["designs"], (same["sta"], qor["sta"])

# Another placement of the same design takes the netlist from the last run.
again, _, kept = synth("seed", *placed, *sized_once, "synth.place.gp_seed=2", work=root / "placed")
taken = [step for step in again if step.startswith("synth.backsynth.carried=")]
assert len(taken) == 1 and taken[0].endswith(".cells=0.fresh=0") and kept == cleanup, (again, kept, cleanup)

# With the buffers left as they are, only strengths change.
assert any(r["removed"] + r["hoisted"] for r in rounds), rounds
_, kept_buffers, _ = synth("kept_buffers", *placed, *sized_once, "synth.place.policy.no_buffer_edits=true")
sizes = kept_buffers["place"]["sizing"]
assert sizes and not any(r["removed"] + r["hoisted"] for r in sizes) and any(r["downsized"] for r in sizes), sizes

# The buffers can also stay a model, or go.
_, _, virtual = synth("virtual", *placement, "synth.place.virtual_data_buffers.realize=false")
assert virtual["kept"] == 0, virtual
automatic, estimate, held = synth("automatic", *placement)
assert held["kept"] == 0 and not any(s.startswith("synth.fanout.realized") for s in automatic), (held, automatic)
assert estimate["sta"]["designs"][0]["virtual_buffers"]["estimate"], estimate["sta"]
# Use a mapped cover for whole-module reuse. A generated arithmetic winner
# has its own replay path. Change the placement seed and also export a copy.
mapped = (*placement, "synth.ware.direct=false")
initial, _, held = synth("mapped", *mapped)
again, estimate, again_held = synth("mapped_seed", *mapped, "synth.place.gp_seed=2", work=root / "mapped",
                                   extra=("--emit-dir", f"synth-lg:{root}/mapped_copy"))
assert any(s.startswith("synth.backsynth.carried=") and s.endswith(".cells=0.fresh=0") for s in again), again
assert [s for s in again if s.startswith("synth.fanout.check.")] == [s for s in initial if s.startswith("synth.fanout.check.")]
assert sum(s.startswith("synth.export.trials=") for s in again) == 1 and again_held == held, (again, again_held)
assert estimate["sta"]["designs"][0]["virtual_buffers"]["estimate"], estimate["sta"]
_, _, stripped = synth("stripped", *placed, "synth.place.buffer_cleanup=true")
assert stripped["kept"] == 0 and stripped["removed"] > 0, stripped

# Start this check with real buffers already in the input netlist. A fresh mapping
# for routing keeps them virtual even if asked for a realized synthesis export.
for name, options, trees in (("routed", (), True), ("late_resets", ("synth.place.pcrs.reset_after_gr=true",), False),
                             ("frozen", ("synth.place.policy.no_resynthesis=true",), False)):
    steps, *_ = synth(name, *placed, "synth.route=true", "synth.input_mapped=true", *options,
                      design=f"lg:{root}/alone/synth/net", until="final_plan.clock_tree")
    assert "final_plan.size" in steps and "global_router.size" not in steps, (name, steps)
    for layout in ("out.def", "size_0/out.def"):
        assert ("__pcrs_rst" in (root / name / "synth/place" / layout).read_text()) == trees, (name, layout)

# The data buffers of a routed run are realized after the global route. Those of synthesis stay until then.
sized = {name: int(re.search(r"^COMPONENTS (\d+)", (root / name / "synth/place/size_0/out.def").read_text(), re.M)[1])
         for name in ("placed", "kept_buffers", "late_resets")}
assert sized["late_resets"] == sized["kept_buffers"] > sized["placed"], sized

# The recovery after the late buffers takes weaker gates and nothing else: no cell comes, goes or moves, the clock tree and the registers
# keep their cells, and the worst path is as slow as it was.
def cells_of(work):
    """Of each cell in the layout: its master and its corner."""
    text = re.search(r"^COMPONENTS .*?^END COMPONENTS", (work / "synth/place/out.def").read_text(), re.M | re.S)[0]
    return {n: (m, int(x), int(y)) for n, m, x, y in re.findall(r"^\s*- (\S+) (\S+) .*(?:PLACED|FIXED) \( (-?\d+) (-?\d+) \)", text, re.M)}


def widths():
    text = (data / "cells.lef").read_text()
    return {m: float(w) for m, w in re.findall(r"^MACRO (\S+)$.*?SIZE\s+([\d.]+)", text, re.M | re.S)}


tight = root / "tight.sdc"
# Missed, so that the steps before it keep the area. The loads of the ports give cells that can become weaker and others that cannot.
tight.write_text("create_clock -name clk -period 0.05 [get_ports clk]\nset_load 0.04 [all_outputs]\n")
# Isolate meet_limits and recover_area on the same starting layout. A
# separate tree or path edit can consume or release the sites being tested.
placed = (*placement, early)
routed = ("synth.route=true", "synth.clock.tree=true", "synth.clock.tree.window_split=false", "synth.timing.local_sizing=false")
steps, plain, _ = synth("spare", *placed, *routed, *sized_once, until="global_router", clock=tight)
assert not any(step.startswith("synth.fanout.realized") for step in steps), steps
assert sum(step.startswith("global_router.realize_buffers.expanded=") for step in steps) == 1, steps
assert not any("recover_area" in step for step in steps), steps
steps, spared, _ = synth("spared", *placed, *routed, "synth.place.meet_limits=off", "synth.place.recover_area=5", until="global_router", clock=tight)
assert "global_router.recover_area.kept=true" in steps, steps
last = spared["place"]["sizing"][-1]
assert last["step"] == "recover_area" and last["accepted"] and last["downsized"] > 0 and last["area_after"] < last["area_before"], last
assert last["wns_after_ps"] >= min(0, last["wns_before_ps"]) - .002 * 70 and spared["place"]["sizing"][:-1] == plain["place"]["sizing"], last
was, now, width = cells_of(root / "spare"), cells_of(root / "spared"), widths()
dbu = int(re.search(r"^UNITS DISTANCE MICRONS (\d+)", (root / "spared/synth/place/out.def").read_text(), re.M)[1])
assert was.keys() == now.keys() and len(was) > 100
changed = {n for n in was if was[n][0] != now[n][0]}
assert len(changed) == last["downsized"], (len(changed), last)
assert not any(n.startswith("__pcrs_clk") or was[n][0].startswith("FD") for n in changed), sorted(changed)
for n in was:
    center = [cell[n][1] + dbu * width[cell[n][0]] / 2 for cell in (was, now)]
    assert was[n][2] == now[n][2] and abs(center[0] - center[1]) <= 1, (n, was[n], now[n])


# At the requested period these same drivers have less time to spare.
# Keep the numeric mode as a control on exactly the same placement.
_, protected, _ = synth("protected", *placed, *routed, "synth.place.meet_limits=off", "synth.place.recover_area=auto",
                        until="global_router", clock=tight)
guarded = protected["place"]["sizing"][-1]
assert guarded["step"] == "recover_area" and guarded["wns_before_ps"] < 0, guarded
assert protected["place"]["sizing"][:-1] == plain["place"]["sizing"], guarded
assert guarded["downsized"] < last["downsized"] and guarded["area_after"] >= last["area_after"], guarded
assert guarded["tns_after_ps"] >= guarded["tns_before_ps"] - 1, guarded


# The step before the recovery ends what exceeds an electrical limit. With half of each limit to stay free that is a good part of the
# drivers. They get stronger where they are, and the recovery does not take the strength back.
steps, met, _ = synth("met", *placed, *routed, "synth.place.meet_limits=50", "synth.place.recover_area=5", until="global_router", clock=tight)
assert steps.index("global_router.meet_limits.kept=true") < steps.index("global_router.recover_area.kept=true"), steps
limits, last = met["place"]["sizing"][-2:]
assert limits["step"] == "meet_limits" and limits["accepted"] and limits["upsized"] > 0 and not limits["downsized"], limits
assert limits["violations_after"] <= limits["violations_before"] and limits["area_after"] > limits["area_before"] == spared["place"]["sizing"][-1]["area_before"], limits
assert last["step"] == "recover_area" and last["accepted"] and last["area_before"] == limits["area_after"], last
now = cells_of(root / "met")
assert was.keys() == now.keys() and not any(n.startswith("__pcrs_clk") and was[n] != now[n] for n in was)


# The rest does not depend on each other.
def slow_ports():
    """Ports that miss far more than the registers do not give the paths between registers time to spare."""
    late = root / "late.sdc"
    # Keep zero output budget and a tight register path. With deferred
    # trees a looser clock leaves all eligible gates at minimum drive.
    late.write_text("create_clock -name clk -period 0.10 [get_ports clk]\nset_output_delay 0.10 -clock clk [all_outputs]\n")
    _, qor, _ = synth("slow_ports", *placed, *routed, "synth.place.recover_area=2", until="global_router", clock=late)
    last = qor["place"]["sizing"][-1]
    assert last["step"] == "recover_area" and last["accepted"] and last["downsized"] > 0, last
    assert last["tns_after_ps"] >= last["tns_before_ps"] - 1, last


def warned(name, *options, flow=placed, until=None):
    """The sizing steps that were asked for and could not run."""
    diagnostics = root / f"{name}.jsonl"
    synth(name, *flow, *options, until=until, extra=("--emit", f"diagnostics:{diagnostics}"))
    return [w["message"] for w in map(json.loads, filter(None, diagnostics.read_text().splitlines())) if w["code"] == "sizing-step-skipped"]


def skipped():
    messages = warned("skipped", "synth.place.path_size=10")  # it needs a global route
    assert len(messages) == 1 and "path_size" in messages[0], messages


def explicit_paths():
    # The physical timer can size a placed path independently of which mapper made it.
    mapper = sys.argv[1] if len(sys.argv) > 1 else "bsyn"
    recipe, _, _ = synth("explicit_paths", *placement, f"synth.mapper={mapper}", "synth.place.path_size=20",
                         "synth.route=true", until="global_router")
    assert any(step.startswith("global_router.path_size.proposed=") for step in recipe), recipe
    report = json.loads((root / "explicit_paths/synth/place/path_size.json").read_text())
    assert 0 <= report["trials"] <= 20, report


def not_asked():
    messages = warned("not_asked")
    assert not messages, messages
    # Nor did anybody ask for the path trials that a routed run makes by itself when it sizes the placement.
    messages = warned("not_sized", "synth.route=true", "synth.clock.tree=true", "synth.place.resize=false", flow=placement, until="global_router")
    assert not messages, messages


def refused():
    for value in (-1, 1000001):
        synth("refused", *placed, f"synth.place.path_size={value}", refused="path_size")


with ThreadPoolExecutor() as pool:
    for case in [pool.submit(f) for f in (slow_ports, skipped, explicit_paths, not_asked, refused)]:
        case.result()

print("ok")
