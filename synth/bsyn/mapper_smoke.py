# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Run the fused BSYN entry point, replay its decisions and prove the emitted graph."""

import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("tech/lhdfake2n/base/cells.lib")
rtl = root / "alu.v"
rtl.write_text("""module alu(input clk, input [7:0] a, b, input sel, output reg [7:0] y);
  reg [7:0] operand_q, mix_q;
  reg valid_q;
  always @(negedge clk) begin
    operand_q <= a;
    mix_q <= a ^ b;
    valid_q <= sel;
    y <= valid_q ? operand_q + b : mix_q;
  end
endmodule
""")
sdc = root / "alu.sdc"
sdc.write_text("""create_clock -name clk -period 1 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {sel a* b*}]
set_output_delay -clock clk 0 [all_outputs]
""")


def run(*args):
    result = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert not result.returncode, (args, result.stdout[-1400:], result.stderr[-1400:])
    return result.stdout


work = root / "work"
common = [
    "synth", rtl, "--top", "alu", "--workdir", work, "--stats",
    "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
    "--set", "synth.fanout.audit=true", "--set", "synth.backsynth.prove=true",
]
args = [*common, "--set", "synth.covers=false"]
run("compile", rtl, "--top", "alu", "--emit-dir", f"lg:{root}/ref", "--workdir", root / "compile")
run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")


def check_register_names():
    # The 25 mapped bits must reconstruct the three internal registers and
    # the output by name alone. The separate LEC below proves equivalence.
    stats = run("pass", "semdiff", "--ref", f"lg:{root}/ref", "--impl", f"lg:{work}/synth/net",
                "--lib", f"lg:{root}/cells", "--top", "alu", "--stats",
                "--set", "pass.semdiff.state_pairing=false")
    assert "registers ref 4/4 paired (100.0%), impl 4/4 — ref pairs by name 4, by structure 0" in stats, stats


# The standalone native mapper accepts the same direct seed options from TOML.
config = root / "direct.toml"
config.write_text("""[pass.bsyn]
topology = "xag"
prefix = false

[synth.backsynth]
seed = "balanced"
prove = true
""")
run("pass", "bsyn", f"lg:{root}/ref", "--top", "alu", "--config", config,
    "--set", f"synth.liberty={lib}",
    "--workdir", root / "direct", "--emit-dir", f"lg:{root}/direct-lg", "--result-json", root / "direct.json")
direct = json.loads((root / "direct.json").read_text())["recipe"]
for setting in ("seed:balanced", "topology:xag", "prefix:false", "prove:true"):
    assert any(setting in step.split() for step in direct), direct

# An output library does not grant ownership of a report beside it.
neighbor = root / "standalone.qor.json"
neighbor.write_text("previous report")
run("pass", "bsyn", f"lg:{root}/ref", "--top", "alu", "--set", f"synth.liberty={lib}",
    "--set", "synth.boundary_bits=false", "--emit-dir", f"lg:{root}/standalone", "--result-json", root / "standalone.json")
standalone = json.loads((root / "standalone.json").read_text())
assert standalone["qor"]["mapper"] == "bsyn" and not standalone["qor"]["incremental"]["enabled"]
assert any("boundary_bits:false" in step.split() for step in standalone["recipe"])
assert standalone["outputs"] == [str(root / "standalone")] and neighbor.read_text() == "previous report"

# An unconstrained default invocation still builds the balanced seed.
assert json.loads(run("describe", "synth.mapper"))["default"] == "bsyn"
assert json.loads(run("describe", "pass.bsyn.topology"))["default"] == "rewritten"
assert json.loads(run("describe", "synth.backsynth.delay_exponent"))["default"] == "2"
run("synth", rtl, "--top", "alu", "--workdir", root / "unconstrained",
    "--set", f"synth.liberty={lib}", "--result-json", root / "seed.json")
seed = json.loads((root / "seed.json").read_text())
assert any("seed:balanced" in step.split() for step in seed["recipe"]), seed["recipe"]
assert not seed["qor"].get("bsyn"), seed["qor"].get("bsyn")

# The default and an explicit BSYN request must share the timed search journal.
plain = ["--set", "synth.backsynth.cell_work=0"]
cold = run(*args, *plain, "--result-json", root / "cold.json")
check_register_names()
search = json.loads((root / "cold.json").read_text())["qor"]["bsyn"]
assert search["selected"]["timed_endpoints"] >= search["seed"]["timed_endpoints"] > 0, search
assert search["selected"]["wns_ps"] >= search["seed"]["wns_ps"] - 0.0001, search
assert "synth.backsynth.balanced.upstream" in cold, cold
commits = int(re.search(r" commits=(\d+)", cold)[1])
assert f" stored={commits} " in cold, cold
warm = run(*args, "--set", "synth.mapper=bsyn", "--set", "pass.bsyn.topology=rewritten",
           "--set", "synth.backsynth.replay=only", "--result-json", root / "warm.json")
replay = json.loads((root / "warm.json").read_text())["qor"]["bsyn"]
assert replay["selected"] == search["selected"], (search, replay)
assert " trials=0 " in warm and f" replayed={commits} " in warm, warm
check_register_names()
report = root / "lec.json"
run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "alu", "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", report)
lec = json.loads(report.read_text())["lec"]
assert lec["verdict"] == "proven-full" and not lec["bounded"], lec

# The extra round sees the finished netlist and shares the timer call ceiling.
assert "cell_choices" not in search
# A path is selected as a whole or not at all: a budget below its windows changes no path and says so. The round that
# pairs two functions in one cell visits each cell once, outside this budget.
run(*args, "--set", "synth.backsynth.cell_work=1", "--set", "synth.backsynth.replay=off",
    "--result-json", root / "starved.json")
[starved] = json.loads((root / "starved.json").read_text())["qor"]["bsyn"]["cell_choices"]
assert starved["exhausted"] and starved["commits"] == starved["paired"], starved
# A stage without a model, as a cell with two outputs, ends a path. A piece of one window fits in the one credit.
assert starved["stop"] == "work" and starved["paths"] <= 1 and starved["interrupted"], starved
assert json.loads(run("describe", "synth.backsynth.cell_work"))["default"] == "4000000"
assert json.loads(run("describe", "synth.backsynth.cell_trade"))["default"] == "true"
run(*args, "--set", "synth.backsynth.replay=off", "--result-json", root / "choices.json")
extra = json.loads((root / "choices.json").read_text())["qor"]["bsyn"]
[choices] = extra["cell_choices"]
assert 0 < choices["work"] <= 4000000 and choices["calls"] + extra["calls"] <= 80, extra
assert not choices["exhausted"], choices
# The rounds end when no traced path gains, with credits to spare. Every path was selected as a whole.
assert choices["stop"] == "converged" and choices["rounds"] >= 1 and choices["paths"] > 0, choices
assert not choices["interrupted"] and choices["candidates"] > 0, choices
# The design meets setup with time to spare. Slack beyond a tenth of the period is worth nothing, so it goes for area.
seed, selected = choices["seed"], choices["selected"]
assert selected["cell_area"] < seed["cell_area"] and seed["wns_ps"] > selected["wns_ps"] >= 100 and selected["tns_ps"] == 0, choices
run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "alu", "--set", "formal.effort=proof", "--workdir", root / "choices-proof", "--result-json", report)
assert json.loads(report.read_text())["lec"]["verdict"] == "proven-full"


# Direct seeds build the arithmetic before the window search. Switch carry
# networks in the same workdir to catch both dropped flags and stale reuse.
def direct(adder):
    net = root / "direct.v"
    run(*args, "--set", "synth.backsynth.seed=balanced", "--set", "synth.backsynth.rounds=0",
        "--set", f"synth.adder={adder}", "--emit", f"verilog:{net}")
    return net.read_bytes()


ripple = direct("rca")
assert direct("prefix") != ripple
assert direct("rca") == ripple

# Reuse the workdir after an explicit XAG run. Omitting the topology maps one
# graph that holds both structures, and the chosen
# seed still has to pass SAT.
balanced = [*args, "--set", "synth.backsynth.seed=balanced"]
run(*balanced, "--set", "pass.bsyn.topology=xag")


def topologies(*extra):
    proc = subprocess.run(["lhd/lhd", *balanced, *extra, "-d", "backseed-topology"],
                          capture_output=True, text=True, check=True)
    regions = {}
    for line in (proc.stdout + proc.stderr).splitlines():
        if '"code":"backseed-topology"' in line:
            fields = json.loads(line)["message"].split()
            regions.setdefault(fields[1], {})[fields[2]] = fields[-1]
    assert regions, proc.stderr[-1400:]
    return regions


for mapped in topologies().values():
    assert set(mapped) == {"rewritten"}, mapped
check_register_names()
assert direct("rca") == ripple

# With exactly the two mandatory calls, do not map unpriced alternatives.
# Allow enough calls to measure covers, then replay on the same reference.
sdc.write_text(sdc.read_text().replace("-period 1 ", "-period 0.01 "))

# An automatic seed competes against a native register-rooted cover. Both
# candidates stay virtual, including during sizing and backward search.
auto_log = run(*common, "--set", "synth.backsynth.calls=80", "--set", "synth.backsynth.replay=off",
               "--result-json", root / "auto_seed.json")
assert "backward cover native " in auto_log, auto_log
assert "synth.fanout.realized" in auto_log, auto_log


def covers(calls, replay="off", band=None, full=False):
    out = root / "covers.json"
    # Two calls leave no room to move the aim. Work towards the requested clock in all runs, so that the scores compare.
    log = run(*common, "--set", "synth.backsynth.seed=balanced", "--set", f"synth.backsynth.calls={calls}", "--set", "synth.backsynth.aim=requested",
              *(["--set", f"synth.backsynth.critical_band_percent={band}"] if band is not None else []),
              *(["--set", "synth.timing.local_sizing=false", "--set", "synth.timing.fast_candidates=false"] if full else []),
              "--set", f"synth.backsynth.replay={replay}", "--result-json", out)
    assert "backward cover native " not in log, log
    data = json.loads(out.read_text())
    b = data["qor"]["bsyn"]
    assert b["calls"] <= calls and b["baseline"]["wns_ps"] < 0, b
    assert any(s.startswith("synth.covers.tried=") for s in data["recipe"]) == (calls > 2)
    return b


base = covers(2)
assert base["cover_calls"] == 0 and base["baseline"] == base["seed"] == base["selected"]
priced = covers(80)
assert 2 < priced["cover_calls"] < priced["calls"]
# Covers that compete are sized along their worst paths only, a single one everywhere. Where all get all sizes, the first one does
# not depend on the calls that follow.
assert priced["baseline"]["wns_ps"] <= base["baseline"]["wns_ps"] + 0.0001, (priced["baseline"], base["baseline"])
assert covers(80, full=True)["baseline"] == covers(2, full=True)["baseline"]
assert priced["seed"]["wns_ps"] >= base["baseline"]["wns_ps"] - 0.0001
again = covers(80, "only")
assert covers(80, "only", band=5)["selected"] == priced["selected"]
assert covers(80, band=5)["selected"] == priced["selected"]
for key in ("baseline", "seed", "selected"):
    assert again[key] == priced[key], (key, again, priced)

trade = covers(80, band=5.5)
assert trade["baseline"] == priced["baseline"]
for key in ("wns_ps", "tns_ps"):
    assert trade["selected"][key] >= trade["baseline"][key] - 0.0001, trade
assert covers(80, "only", band=5.5)["selected"] == trade["selected"]
disabled = covers(80, band=0)
# This fixture chooses different edits with trading disabled. Both policies
# must start from the same baseline and replay their own selected graph.
assert disabled["baseline"] == priced["baseline"]
assert disabled["selected"] != priced["selected"]
for key in ("wns_ps", "tns_ps"):
    assert disabled["selected"][key] >= disabled["baseline"][key] - 0.0001, disabled
assert covers(80, "only", band=0)["selected"] == disabled["selected"]
assert covers(80, "only")["selected"] == priced["selected"]
