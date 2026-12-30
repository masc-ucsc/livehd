# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A run with another option ends as in an empty work directory, whatever the last run left there. So does the way back, and a run
after one that was stopped."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
tech = "tech/lhdfake2n/base"
lef = (f"synth.lef={tech}/tech.lef,{tech}/cells.lef", "synth.rcx_rules=")
for top, msb in (("m", 8), ("wide", 11)):  # the cell rounds of the wide one change cells in a second pass too
    (root / f"{top}.v").write_text(f"""module {top}(input clk, input [{msb}:0] a, b, c, input s, output reg [{msb}:0] y, output reg [{msb}:0] z, output reg p);
  reg [{msb}:0] ra, rb, rc; reg rs;
  wire [{msb}:0] sum = ra + rb;
  wire [{msb}:0] mix = sum < rc ? sum ^ rb : (sum & rc) | ra;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c; rs <= s;
    y <= mix + rc; p <= ^mix & (sum > ra); z <= rs ? ra & rb : ra - rb;
  end
endmodule
""")
for bits in (24, 32):
    sum_msb = bits.bit_length() - 1
    (root / f"count{bits}.v").write_text(f"""module count{bits}(input clk, input [{bits - 1}:0] a, input [{sum_msb}:0] t,
    output reg [{sum_msb}:0] q, output reg ge);
  reg [{bits - 1}:0] ra; reg [{sum_msb}:0] rt, s; integer i;
  always @* begin s = 0; for (i = 0; i < {bits}; i = i + 1) s = s + ra[i]; end
  always @(posedge clk) begin ra <= a; rt <= t; q <= s; ge <= s >= rt; end
endmodule
""")
for top, period in (("m", 0.03), ("wide", 0.03), ("count24", 0.08), ("count32", 0.08)):  # out of reach, so that the search and the sizing have work
    (root / f"{top}.sdc").write_text(f"""create_clock -name clk -period {period} [get_ports clk]
set_input_delay -clock clk 0 [all_inputs -no_clocks]
set_output_delay -clock clk 0 [all_outputs]
""")
# Each option changes what a run does with the records of the last one: with its sizes, its requests, its search, its buffer trees and
# the forms of its regions. The last one has a run with another value before it, the others one without options.
options = {"synth.timing.local_sizing=false": (), "synth.backsynth.arrival_credit=true": (), "synth.backsynth.rounds=1": (),
           "synth.place.virtual_data_buffers.realize=true": (), "synth.delay=5": ("synth.delay=400",)}


def synth(work, *sets, top="m"):
    net, result = work.with_suffix(".v"), work.with_suffix(".json")
    given = [f"synth.liberty={tech}/cells.lib", f"synth.sdc={root}/{top}.sdc", "lhd.jobs=1", *sets]
    proc = subprocess.run(["lhd/lhd", "synth", root / f"{top}.v", "--top", top, "--workdir", work, "--emit", f"verilog:{net}", "--result-json", result,
                           *(arg for option in given for arg in ("--set", option))], capture_output=True, text=True)
    assert proc.returncode == 0, (sets, proc.stderr[-1500:], proc.stdout[-1000:])
    report = json.loads(result.read_text())["qor"]["bsyn"]
    return net.read_bytes(), report["seed"], report["selected"]


def runs(name, *steps, start=None, top="m"):
    """One after the other in the same directory: a new one, or a copy of `start`."""
    if start:
        shutil.copytree(root / start, root / name, symlinks=True)
    return [synth(root / name, *sets, top=top) for sets in steps]


def change(option):
    n, before = list(options).index(option), options[option]
    alone, = runs(f"clean{n}", (option,))
    if before:
        start, there, back = runs(f"changed{n}", before, (option,), before)
    else:
        start, (there, back) = first, runs(f"changed{n}", (option,), (), start="first")
    changes.add(alone[0] != first[0])
    return {option: there == alone, f"back from {option}": back == start}


def replay():
    """What a run with a replay mode leaves is not how a search goes on. Such a run finds what the search before it left."""
    clean, = runs("search", (), top="count32")
    _, after = runs("only", ("synth.backsynth.replay=only",), (), top="count32")
    _, back = runs("resume", ("synth.backsynth.replay=resume",), (), top="count32", start="search")
    return {"after replay=only": after == clean, "back from replay=resume": back == clean}


def placement():
    """A DEF to learn from is an option as well."""
    runs("placed", (*lef, "synth.place=true", "synth.place.utilization=0.30"), top="count24")
    learn = (*lef, f"synth.backsynth.def={root}/placed/synth/place/out.def")
    clean, = runs("unplaced", lef, top="count24")
    alone, after = runs("def", learn, lef, top="count24")
    there, back = runs("to_def", learn, lef, top="count24", start="unplaced")
    return {"a DEF": there == alone, "after a DEF": after == clean, "back from a DEF": back == clean}


def report():
    """A run that only reports more goes on from the last one."""
    there, = runs("report", ("synth.lint.fanout.edges=64", "synth.fanout.audit=true"), start="first")
    return {"a report": there == first and not (root / "report/bsyn_cache_others").exists()}


def stopped():
    """A run that was stopped after the first pass of the cell rounds left the record of that pass, and nothing of what comes later."""
    whole, = runs("whole", (), top="wide")
    work = shutil.copytree(root / "whole", root / "stopped", symlinks=True) / "bsyn_cache/backsynth"
    for name in ("cells2", "mapper"):
        shutil.rmtree(work / name)
    (work / "requests").unlink()
    return {"after a stopped run": runs("stopped", (), top="wide")[0] == whole}


first, = runs("first", ())
changes = set()
with ThreadPoolExecutor() as pool:
    cases = [pool.submit(change, option) for option in options] + [pool.submit(case) for case in (replay, placement, report, stopped)]
same = {what: good for case in cases for what, good in case.result().items()}
assert any(changes), "no option does anything here"
assert all(same.values()), f"not as in an empty directory: {[what for what, good in same.items() if not good]}"
assert runs("first", ())[0] == first, "the same options again"
