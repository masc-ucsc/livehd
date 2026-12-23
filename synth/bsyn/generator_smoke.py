# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare the published BSYN multiplier against pinned controls and prove the mapped graph."""

import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("inou/lefdef/tests/data/sky130hd.lib")
rtl = root / "m.v"
rtl.write_text("""module m(input clk, input [5:0] a,b, output reg y);
  wire [11:0] p = a*b;
  always @(posedge clk) y <= p[5];
endmodule
""")


def run(*args):
    result = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert not result.returncode, (args, result.stdout[-1200:], result.stderr[-1200:])
    return result.stdout


def synth(name, method="auto", period=0.1, area=0, replay="off", source=rtl, generator=None, compare=True):
    work = root / name
    work.mkdir(exist_ok=True)
    sdc = work / "m.sdc"
    if not sdc.exists():
        sdc.write_text(f"""create_clock -name clk -period {period} [get_ports clk]
set_input_delay -clock clk 0 [get_ports {{a* b*}}]
set_output_delay -clock clk 0 [all_outputs]
""")
    log = run("synth", source, "--top", "m", "--workdir", work, "--stats", "--result-json", work / "r.json",
        "--emit", f"verilog:{work}/m.v", "--set", "synth.mapper=bsyn", "--set", "synth.backsynth.seed=native", "--set", f"synth.liberty={lib}",
        "--set", f"synth.sdc={sdc}", "--set", "synth.covers=false", "--set", "synth.backsynth.rounds=0",
        *(["--set", "pass.usyn.tmap_trials=2"] if compare else []),
        *(["--set", f"synth.backsynth.generator={generator}"] if generator else []), "--set", f"synth.multiplier={method}",
        "--set", f"synth.backsynth.max_area={area}", "--set", f"synth.backsynth.replay={replay}")
    report = json.loads((work / "r.json").read_text())
    trials = [r for r in report["recipe"] if r.startswith("synth.backsynth.generator ")]
    phases = [p["name"] for p in report["phases"]]
    # The winner has already been sized, even if the generator found no
    # eligible alternative. Explicit controls size just once at publication.
    assert phases.count("pass.tmap.size_reuse") == bool(trials), (trials, phases)
    assert phases.count("pass.tmap.size") == 1 + any(" accepted " in t or " rejected " in t for t in trials), (trials, phases)
    assert len([r for r in report["recipe"] if r.startswith("synth.tmap.size.")]) == 1
    native = json.loads((work / "synth/qor.json.usyn.json").read_text())
    arithmetic = native["arithmetic"]
    selected = [t for t in native["mapping_trials"] if t["selected"]]
    # USYN records the winner only when it compares mapping profiles.
    if compare:
        assert len(selected) == 1, selected
    else:
        assert native["mapping_trials"] == [], native["mapping_trials"]
    if replay == "only":
        # Both the original and alternate have compatible plans. Their
        # winning result is then published with no third sizing call.
        assert "sizing calls: 0 full, 0 local, 2 replay only, 1 generator results reused" in log, log
    if method != "auto":
        assert not trials and arithmetic["multiplier"] == method, (trials, arithmetic)
    if any(" accepted " in t for t in trials):
        region = "m.m" if source.suffix == ".prp" else "m"
        if compare:
            assert selected[0]["reason"] == f"timing-driven csa in {region}", selected
        assert arithmetic["multiplier_override"] == {"region": region, "multiplier": "csa"}, arithmetic
    else:
        assert "multiplier_override" not in arithmetic, arithmetic
    return (work / "m.v").read_bytes(), report["qor"]["bsyn"]["seed"], trials


def prove(name):
    report = root / name / "proof.json"
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{root}/{name}/synth/net", "--lib", f"lg:{root}/cells",
        "--top", "m", "--set", "formal.effort=proof", "--workdir", root / name / "proof", "--result-json", report)
    lec = json.loads(report.read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
tdm = synth("tdm", "tdm")
csa = synth("csa", "csa")
dadda = synth("dadda", "dadda")
assert tdm[0] != csa[0]
auto = synth("auto")
assert len(auto[2]) == 1 and " accepted " in auto[2][0], auto[2]
# The generator keeps the mapping profile that won for the multiplier it replaces. The pinned one chooses its own.
assert csa[1]["wns_ps"] <= auto[1]["wns_ps"] > tdm[1]["wns_ps"], (auto[1], csa[1], tdm[1])
assert synth("explicit", generator="timing") == auto
disabled = synth("disabled", generator="off")
assert not disabled[2] and disabled[:2] == tdm[:2], disabled
assert synth("auto", replay="only")[:2] == auto[:2]
prove("auto")
single = synth("single", compare=False)
assert len(single[2]) == 1 and " accepted " in single[2][0], single[2]
assert single[:2] == synth("csa_single", "csa", compare=False)[:2]  # one profile: the same netlist as the pinned one
prove("single")
limited = synth("limited", area=1)
assert limited[:2] == tdm[:2] and " rejected " in limited[2][0], limited[2]
prove("limited")
loose = synth("loose", period=20)
assert loose[1]["wns_ps"] > 0 and "no eligible" in loose[2][0], loose[1:]

# Sign-extended rectangular product with an explicitly unsigned second operand.
rtl.write_text("""module m(input clk, input signed [3:0] a, input [2:0] b, output reg signed [7:0] y);
  always @(posedge clk) y <= a * $signed({1'b0, b});
endmodule
""")
for method in ("tdm", "csa", "dadda"):
    synth("mixed_" + method, method)
    prove("mixed_" + method)

# Check source pins independently of CLI pins on the same failing path.
source = root / "m.prp"
for method, control in (("auto", auto), ("tdm", tdm), ("csa", csa), ("dadda", dadda)):
    source.write_text(f"""pub mod m::[timecheck=false,synth.multiplier="{method}"](clk:Clock, a:U6, b:U6) -> (y:U1@[]) {{
  reg r:U1:[ordering="old"] = 0b?
  r = (a*b)#[5..=5]
  y = r
}}""")
    _, seed, trials = synth("source_" + method, source=source)
    assert seed["wns_ps"] == control[1]["wns_ps"], (method, seed)
    assert bool(trials) == (method == "auto"), (method, trials)
