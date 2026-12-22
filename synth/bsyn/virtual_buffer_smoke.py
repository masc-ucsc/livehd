# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""An internal register drives 24 loads: virtual stages through synthesis, real ones in its netlist."""

import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("inou/lefdef/tests/data/sky130hd.lib")
rtl = root / "fan.v"
rtl.write_text("""module fan(input clk, input [23:0] d, input a, b, output reg [23:0] q);
  reg sel;
  always @(posedge clk) begin
    sel <= a;
    q <= (d & {24{sel}}) ^ {24{b}};
  end
endmodule
""")
sdc = root / "fan.sdc"
sdc.write_text("""create_clock -name clk -period 1 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {a b d*}]
set_output_delay -clock clk 0 [all_outputs]
""")


def run(*args):
    p = subprocess.run(["lhd/lhd", *args], text=True, capture_output=True)
    assert p.returncode == 0, (args, p.stderr[-1300:], p.stdout[-1100:])


work = root / "work"


def synth(virtual=True, replay="off", realize=None):
    report = root / "r.json"
    run("synth", rtl, "--top", "fan", "--workdir", work, "--stats", "--result-json", report,
        "--emit", f"verilog:{root}/out.v", "--set", "synth.mapper=bsyn", "--set", f"synth.liberty={lib}",
        "--set", f"synth.sdc={sdc}", "--set", "synth.covers=false", "--set", "synth.fanout.audit=true",
        "--set", "synth.fanout.max=4",
        *(["--set", f"synth.backsynth.virtual_buffers={str(virtual).lower()}"] if virtual != "auto" else []),
        *(["--set", f"synth.place.virtual_buffers.realize={str(realize).lower()}"] if realize is not None else []),
        "--set", f"synth.backsynth.replay={replay}")
    audit = json.loads((work / "synth/fanout.json").read_text())
    result = json.loads(report.read_text())
    qor = result["qor"]
    score = qor["bsyn"]["selected"]
    sta = qor["sta"]["designs"][0]
    assert score["fanout_over"] == 0 and score["timed_endpoints"] == 49, score
    wide = [n for n in audit["nets"] if n["role"] == "data" and n["loads"] > 4]
    built = [step for step in result["recipe"] if step.startswith("synth.fanout.realized ")]
    assert len(built) == (virtual is not False and realize is not False), result["recipe"]
    if virtual == "auto":
        # Without a placement the trees exist before sizing, and the last step only shields and sizes.
        assert score["virtual_buffers"] == 0 and "virtual_buffers" not in sta, (score, sta)
        assert not wide and audit["checked"]["over"] == 0, (wide, audit["checked"])
    elif built:
        # The search timed virtual trees. The netlist, its audit and its timing have the cells.
        assert score["virtual_trees"] == 2 and score["virtual_buffers"] > 0, score
        assert built[0].startswith("synth.fanout.realized nets=2 ") and " over=0 " in built[0], built
        assert not wide and audit["checked"]["over"] == 0 and "virtual_buffers" not in sta, (wide, audit["checked"])
        assert not any(n["virtual"] for n in audit["nets"] if n["role"] == "data")
    elif virtual is not False:
        assert any(n["kind"] == "register" and n["loads"] == 24 for n in wide), wide
        assert all(n["virtual"] and n["limit"] == 4 for n in wide), wide
        assert any(n["role"] == "data" and n["kind"] == "input" and n["loads"] == 1 and not n["virtual"]
                   for n in audit["nets"])
        estimate = sta["virtual_buffers"]
        assert estimate["internal_data"] and estimate["estimate"], estimate
        modeled = sum(n["virtual"] for n in audit["nets"] if n["role"] == "data")
        assert estimate["timed_as_trees"] == score["virtual_trees"] == modeled >= len(wide)
        assert estimate["estimated_buffers"] == score["virtual_buffers"] > 0
        assert estimate["estimated_area"] == score["virtual_area"] > 0
        assert abs(sta["area"] + score["virtual_area"] - score["cell_area"]) < 0.001
    else:
        assert not wide and "virtual_buffers" not in sta, wide
        assert score["virtual_buffers"] == 0
    return (root / "out.v").read_bytes(), score


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")


def prove(tag):
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
        "--top", "fan", "--set", "formal.effort=proof", "--workdir", root / tag, "--result-json", root / "lec.json")
    lec = json.loads((root / "lec.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], (tag, lec)


kept = synth(realize=False)
assert synth(True, realize=False) == kept
assert synth(True, "only", realize=False) == kept
prove("virtual")
cold = synth()
prove("realized")
assert cold[0] != kept[0] and cold[1] == kept[1]  # one search, two exports
assert synth(True) == cold
assert synth(True, realize=True) == cold
assert synth(True, "only") == cold
# Exercise both directions in one workdir. The caches must distinguish the two representations.
assert synth(False)[0] != cold[0]
assert synth(realize=False) == kept
assert synth() == cold
default = synth("auto")
prove("default")
assert synth("auto", "only") == default
assert synth() == cold

# Placement receives the unexpanded nets. The same case can be costed
# from placement RC or realized at the selected global route.
for route in (False, True):
    name = "global" if route else "placed"
    report = root / (name + ".json")
    run("synth", rtl, "--top", "fan", "--workdir", root / name, "--result-json", report, "--stats",
        "--set", "synth.mapper=bsyn", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
        "--set", "synth.fanout.max=4", "--set", "synth.fanout.audit=true",
        "--set", "synth.rcx_rules=",
        "--set", "synth.place=true", "--set", f"synth.lef={lib.with_suffix('.tlef')},{lib.with_suffix('.lef')}",
        "--set", "synth.place.grid.density=8", "--set", "synth.place.iterations=80",
        *(["--set", "synth.route=true", "--set", "lhd.steps=light", "--until", "detail_router.preroute"] if route else []))
    result = json.loads(report.read_text())
    if route:
        assert any(step.startswith("global_router.realize_buffers.expanded=2.buffers=")
                   and int(step.split("=")[-1]) > 0 for step in result["recipe"]), result["recipe"]
        assert "synth.fanout.placed.over=0" in result["recipe"], result["recipe"]
    else:
        estimate = result["qor"]["sta"]["designs"][0]["virtual_buffers"]
        assert estimate["all_data_nets"] and estimate["timed_as_trees"] == 2, estimate
