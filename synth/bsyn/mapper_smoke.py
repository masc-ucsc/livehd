# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Run the fused BSYN entry point, replay its decisions and prove the emitted graph."""

import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("inou/lefdef/tests/data/sky130hd.lib")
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
    "--set", "synth.mapper=bsyn", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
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


def color_profile(directory):
    groups = json.loads((directory / "synth/synth_groups.json").read_text())
    top = next(d for d in groups["definitions"] if d["module"] == groups["top"])
    params = top["coloring"]["params"]
    return {key: params[key] for key in ("mapper", "flop_to_flop", "convex", "max_gate", "deep_path", "deep_side", "boundary_wiring")}


def partition(mapper, *settings):
    directory = root / "colors"
    run("synth", rtl, "--top", "alu", "--workdir", directory, "--stats", "--until", "pass.color",
        "--set", f"synth.mapper={mapper}", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
        *(arg for setting in settings for arg in ("--set", setting)))
    return color_profile(directory)


cold = run(*args, "--result-json", root / "cold.json")
protected = dict(mapper="usyn", flop_to_flop=False, convex=True, max_gate=1000, deep_path=30, deep_side=5, boundary_wiring=True)
assert color_profile(work) == protected
assert partition("bsyn", "synth.partition=coarse", "synth.backsynth.seed=native") == protected
assert partition("bsyn", "pass.color.synth.max_gate=4000") == dict(protected, max_gate=4000)
ordinary = dict(mapper="usyn", flop_to_flop=True, convex=False, max_gate=30000, deep_path=60, deep_side=10, boundary_wiring=False)
assert partition("bsyn", "synth.partition=auto") == ordinary
assert partition("usyn") == ordinary
assert partition("bsyn", "synth.partition=fine") == dict(ordinary, mapper="abc", flop_to_flop=False)
assert partition("abc") == dict(ordinary, flop_to_flop=False, convex=True)
check_register_names()
search = json.loads((root / "cold.json").read_text())["qor"]["bsyn"]
assert search["selected"]["timed_endpoints"] >= search["seed"]["timed_endpoints"] > 0, search
assert search["selected"]["wns_ps"] >= search["seed"]["wns_ps"] - 0.0001, search
assert "synth.backsynth.balanced.upstream" in cold, cold
assert not (work / "synth/qor.json.usyn.json").exists()
commits = int(re.search(r" commits=(\d+)", cold)[1])
assert f" stored={commits} " in cold, cold
warm = run(*args, "--set", "synth.backsynth.replay=only", "--result-json", root / "warm.json")
replay = json.loads((root / "warm.json").read_text())["qor"]["bsyn"]
assert replay["selected"] == search["selected"], (search, replay)
assert " trials=0 " in warm and f" replayed={commits} " in warm, warm
check_register_names()
report = root / "lec.json"
run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "alu", "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", report)
lec = json.loads(report.read_text())["lec"]
assert lec["verdict"] == "proven-full" and not lec["bounded"], lec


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

# With exactly the two mandatory calls, do not map unpriced alternatives.
# Allow enough calls to measure covers, then replay on the same reference.
sdc.write_text(sdc.read_text().replace("-period 1 ", "-period 0.01 "))


def covers(calls, replay="off", band=None):
    out = root / "covers.json"
    run(*common, "--set", "synth.backsynth.seed=balanced", "--set", f"synth.backsynth.calls={calls}",
        *(["--set", f"synth.backsynth.critical_band_percent={band}"] if band is not None else []),
        "--set", f"synth.backsynth.replay={replay}", "--result-json", out)
    data = json.loads(out.read_text())
    b = data["qor"]["bsyn"]
    assert b["calls"] <= calls and b["baseline"]["wns_ps"] < 0, b
    assert any(s.startswith("synth.covers.tried=") for s in data["recipe"]) == (calls > 2)
    return b


base = covers(2)
assert base["cover_calls"] == 0 and base["baseline"] == base["seed"] == base["selected"]
priced = covers(80)
assert 2 < priced["cover_calls"] < priced["calls"]
assert priced["baseline"] == base["baseline"]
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
