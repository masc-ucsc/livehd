#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""synth.fanout.max holds in the layout of a routed run, whichever step of it builds the buffer trees. A run that ends before such a
step says how many nets of the netlist it wrote are over the limit."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"]) / "fanout_delivery"
root.mkdir()
data = Path("tech/lhdfake2n/base").absolute()
lhd = str(Path("lhd/lhd").absolute())
source, sdc = root / "dut.v", root / "dut.sdc"
source.write_text("""module dut(input clk, input [7:0] a, input [2:0] s, output reg [23:0] q);
  reg en;
  reg [2:0] rs;
  always @(posedge clk) begin
    en <= ^a;
    rs <= s;
    if (en) q <= {q[15:0], a} ^ {24{rs[0]}};
    else if (rs[1]) q <= {q[22:0], rs[2]};
  end
endmodule
""")
sdc.write_text("create_clock -name clk -period 0.15 [get_ports clk]\n")
CAP = 6


def synth(name, *options, clock=sdc, args=()):
    work, result = root / name, root / f"{name}.json"
    p = subprocess.run([lhd, "synth", source, "--top", "dut", "-q", "--workdir", work, "--result-json", result, *args,
                        *(x for option in (f"synth.liberty={data}/cells.lib", f"synth.lef={data}/tech.lef,{data}/cells.lef", "synth.rcx_rules=",
                                           f"synth.sdc={clock}", f"synth.fanout.max={CAP}", "synth.place=true", "synth.place.utilization=0.30",
                                           "synth.place.grid.density=8", "synth.place.iterations=80", *options) for x in ("--set", option))],
                       capture_output=True, text=True, timeout=250, cwd=root)
    assert p.returncode == 0, (name, p.returncode, p.stderr[-3000:])
    return json.loads(result.read_text()), work / "synth"


def data_loads(layout):
    """The loads of every net of a DEF but the clocks."""
    nets = layout.read_text().split("\nNETS ")[1].split("\nEND NETS")[0].split("\n- ")[1:]
    return sorted((len(re.findall(r"\( \S+ \S+ \)", net.split("+", 1)[0])) - 1 for net in nets
                   if "USE CLOCK" not in net and net.split()[0] != "clk"), reverse=True)


# Each of these switches the realization on the global route off, so the trees are built after global placement.
early = {
    "after_gr": ("synth.place.virtual_buffers.after_gr=false",),
    "legroute": ("synth.place.legroute=false",),
    "verdict": ("synth.place.legroute.verdict=comfort",),
    "frame": ("synth.place.legroute.verdict_frame=legal",),
    "request": ("synth.place.virtual_buffers.after_gr=false", "synth.place.virtual_data_buffers.realize=true"),
}
# These allow the placement no buffer edits, so the mapping builds the trees.
mapped = {name: (f"synth.place.policy.{name}=true",) for name in ("fast", "no_buffer_edits")}


def routed(case):
    name, options, clock = case
    value, out = synth(name, "synth.route=true", *options, clock=clock)
    report = json.loads((out / "timing.json").read_text())["designs"][0] if clock else {}
    return name, data_loads(out / "route/routed.def"), report.get("virtual_buffers"), value["recipe"]


cases = [("late", (), sdc), *((name, options, sdc) for name, options in (early | mapped).items()), ("untimed", early["after_gr"], "")]
with ThreadPoolExecutor(4) as pool:
    for name, loads, estimate, recipe in pool.map(routed, cases):
        assert loads[0] <= CAP and estimate is None, (name, loads[:6], estimate)
        built = [step for step in recipe if re.match(r"final_plan\.virtual_buffers\.expanded=[1-9]", step)]
        assert bool(built) == (name != "late" and name not in mapped), (name, built)

# A restart behind the expansion places and sizes the new cells as the whole run did, which measures from the middle of each cell.
stop = "--until", "final_plan.optimize"
fast = root / "fast.sdc"
fast.write_text(sdc.read_text().replace("0.15", "0.09"))
_, out = synth("restart", "synth.route=true", "lhd.steps=light", *early["after_gr"], clock=fast, args=stop)
layout = (out / "place/out.def").read_bytes()
subprocess.run([lhd, "synth", "-q", "--workdir", root / "restart", "--from", "final_plan.optimize", *stop], check=True, capture_output=True, cwd=root)
assert (out / "place/out.def").read_bytes() == layout

# A placement alone keeps the nets whole unless its trees are asked for, and so does a stop before the realization. With such a
# netlist written the run gives the number of these nets and the way to build their trees.
realize = "synth.place.virtual_data_buffers.realize=true"
netlists = {
    "placed": ((), (), realize),
    "placed_trees": ((realize,), (), None),
    "stopped": (("synth.route=true",), (*stop, "--emit-dir", f"lg:{root}/stopped_lg"), "synth-lg:"),
    "stopped_silent": (("synth.route=true",), stop, None),
    "complete": (("synth.route=true",), ("--emit-dir", f"lg:{root}/complete_lg"), None),
}


def noted(case):
    name, (options, args, build) = case
    notes = root / f"{name}.jsonl"
    notes.touch()
    value, out = synth(name, *options, args=(*args, "--emit", f"diagnostics:{notes}"))
    return name, build, value, out, [n for n in map(json.loads, notes.read_text().splitlines()) if n["code"] == "virtual-trees-delivered"]


with ThreadPoolExecutor(4) as pool:
    for name, build, value, out, notes in pool.map(noted, netlists.items()):
        over = sum(loads > CAP for loads in data_loads(out / "place/out.def"))
        assert (over > 0) == (name in ("placed", "stopped", "stopped_silent")), (name, over)
        assert len(notes) == bool(build) and value["diagnostics_count"]["warnings"] >= len(notes), (name, notes)
        assert not build or notes[0]["message"].startswith(f"{over} net(s) ") and build in notes[0]["hint"], (name, over, notes)
        assert [s.split(".build=")[0] for s in value["recipe"] if s.startswith("synth.fanout.delivered")] == [
            f"synth.fanout.delivered.over={over}"] * bool(build), (name, value["recipe"])
