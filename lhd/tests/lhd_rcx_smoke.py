#!/usr/bin/env python3
"""Check SPEF units, coupling, stage selection and unplaced prediction independence."""
import collections
import json
import math
import os
from pathlib import Path
import re
import shlex
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
data = Path("tech/lhdfake2n/base")
source = root / "chip.v"
source.write_text("""
module chip(input clk, input [7:0] a, b, output reg [8:0] y);
  reg [7:0] q;
  always @(posedge clk) begin
    q <= a ^ b;
    y <= q + {q[2:0], q[7:3]};
  end
endmodule
""")
sdc = root / "chip.sdc"
sdc.write_text("create_clock -name clk -period 5 [get_ports clk]\n")


def run(name, *settings, steps=(), config=None, debug=None):
    work = root / name
    cmd = ["lhd/lhd", "synth", str(source), "--top", "chip", "-q", "--workdir", str(work),
           "--set", f"synth.liberty={data}/cells.lib",
           "--set", f"synth.lef={data}/tech.lef,{data}/cells.lef"]
    if config:
        cmd.extend(["--config", str(config)])
    elif not any(setting.removeprefix("lhd.").startswith("synth.rcx_rules=") for setting in settings):
        cmd.extend(["--set", "synth.rcx_rules="])
    if "synth.timing=false" not in settings:
        cmd.extend(["--set", f"synth.sdc={sdc}"])
    for setting in settings:
        cmd.extend(["--set", setting])
    if steps or debug:
        cmd.remove("-q")
    if debug:
        cmd.extend(["-d", debug])
    if steps:
        cmd.extend(["--result-json", str(work.with_suffix(".json")), *steps])
    p = subprocess.run(cmd, text=True, capture_output=True)
    if p.returncode and steps and work.with_suffix(".json").exists():
        raise AssertionError(json.loads(work.with_suffix(".json").read_text()).get("error"))
    assert p.returncode == 0, p.stderr[-3000:]
    if steps:
        return json.loads(work.with_suffix(".json").read_text())
    if "synth.timing=false" not in settings:
        report = json.loads((work / "synth/timing.json").read_text())
        return report["designs"][0]


def check(path):
    text = path.read_text()
    assert '*DESIGN "chip"' in text and "*C_UNIT 1 FF" in text and "*R_UNIT 1 OHM" in text
    pairs = collections.Counter()
    sections = text.split("*D_NET ")[1:]
    assert sections
    for section in sections:
        assert "*CONN\n" in section and "*END\n" in section
        head, body = section.split("*CAP\n")
        caps, res = body.split("*RES\n")
        assert res.split("*END")[0].strip()
        total = 0
        for line in caps.splitlines():
            fields = line.split()
            assert len(fields) in (3, 4)
            total += float(fields[-1])
            if len(fields) == 4:
                pairs[tuple(sorted(fields[1:3])) + (fields[-1],)] += 1
        assert math.isclose(float(head.splitlines()[0].split()[1]), total, rel_tol=1e-9)
    assert all(v % 2 == 0 for v in pairs.values())
    return len(sections), pairs


syn, untimed, place, gr, dr = [root / (stage + ".spef") for stage in ("syn", "untimed", "place", "gr", "dr")]
# No design is needed to create the rules. Exercise the actual diagnostic,
# including shell quoting and the original tech paths from a configuration.
dest = root / "user's tech"
cfg = root / "tech.toml"
cfg.write_text(f'[synth]\nliberty = "{data}/cells.lib"\nlef = "{data}/tech.lef,{data}/cells.lef"\n')
failure = root / "missing.json"
missing = subprocess.run(["lhd/lhd", "synth", source, "--workdir", dest, "--config", cfg, "--result-json", failure],
                         capture_output=True, text=True)
assert missing.returncode, missing
error = json.loads(failure.read_text())["error"]
assert "synth.rcx_rules is required" in error["message"] and 'synth.rcx_rules=""' in error["hint"], error
generate = shlex.split(next(line for line in error["hint"].splitlines() if " --emit rcx-rules:" in line))
subprocess.run(generate, check=True)
derived = dest / "derived.rules"
assert derived.read_text().startswith("Extraction Rules for OpenRCX\nDensityModel 0\nMetal 1 RESOVER 0")
assert subprocess.run(generate, capture_output=True).returncode  # preserve an existing file
override = root / "RC override.tcl"
override.write_text("set_cmd_units -resistance ohm -capacitance fF\nset_layer_rc -layer M1 -resistance 125 -capacitance 0.4\n")
override_rules = root / "override.rules"
subprocess.run([*generate[:-1], f"rcx-rules:{override_rules}", "--set", f"synth.wire_rc={override}"], check=True)
sections = override_rules.read_text().split("END DIST")
assert float(sections[0].split()[-1]) == 0.125
assert [float(c) for c in sections[1].splitlines()[-2].split()[1:3]] == [0.0001, 0.0001]
copied = root / "copied.rules"
derived.rename(copied)
timed = run("implicit", f"synth.rcx_rules={copied}")
assert timed["parasitics"]["model"] == "rcpred"
assert timed["parasitics"]["identity"] == run("explicit", f"synth.rcx_rules={copied}", f"synth.map.spef={syn}")["parasitics"]["identity"]
cfg.write_text('[synth]\nrcx_rules = ""\n')
disabled = run("disabled", f"synth.map.spef={syn}", config=cfg)
initial = run("mapped", f"lhd.synth.map.spef={syn}")
assert disabled["parasitics"]["identity"] == initial["parasitics"]["identity"]
assert initial["parasitics"]["model"] == "rcpred"
assert check(syn)[0] == initial["parasitics"]["nets"]
assert "*P clk I\n" not in syn.read_text()


def replay_mapped():
    report = root / "replay.json"
    subprocess.run([Path("lhd/lhd").resolve(), "synth", "--result-json", report, "-q"], cwd=root / "mapped/synth", check=True)
    result = json.loads(report.read_text())
    assert str(syn) in result["outputs"]
    return result["recipe"][0].startswith("synth: up to date")


original = syn.read_bytes()
assert replay_mapped()
syn.write_text("stale output\n")
assert not replay_mapped() and syn.read_bytes() == original
syn.unlink()
assert not replay_mapped() and syn.read_bytes() == original
assert replay_mapped()
run("off", "synth.timing=false", f"synth.map.spef={untimed}")
# Timing-driven mapping can select different buffers. Check each netlist
# independently and require repeatable estimates for the same mapped input.
assert check(untimed)[0] > 0
assert "*P clk I\n" not in untimed.read_text()
real = run("real", "synth.place.virtual_clock_buffers.realize=true", "synth.fanout.clock_max=4", f"synth.map.spef={untimed}")
assert "*P clk I\n" in untimed.read_text() and check(untimed)[0] == real["parasitics"]["nets"]
repeat = root / "repeat.spef"
run("repeat", f"synth.map.spef={repeat}")
assert repeat.read_bytes() == syn.read_bytes()
fit = root / "slow.json"
fit.write_text('{"r_ohm_per_track":100}')
slow = run("slow", f"synth.wire_fit={fit}", f"synth.map.spef={repeat}")
assert slow["setup_summary"]["worst_setup"]["slack_ps"] < initial["setup_summary"]["worst_setup"]["slack_ps"]


def wire(name, *settings):
    """The C and R per um that the mapping prices wires with."""
    recipe = run(name, *settings, steps=("--stats",))["recipe"]
    return [float(value) for value in re.findall(r" ware_(?:cap|res):(\S+)", next(step for step in recipe if step.startswith("pass.bsyn ")))]


# That is the metal of a fit which has some. The other members of a fit leave the synthesis metal alone.
cap, res = wire("wire")
vias = root / "vias.json"
vias.write_text('{"k_via":3}')
assert wire("wire_vias", f"synth.wire_fit={vias}") == [cap, res]
assert wire("wire_slow", f"synth.wire_fit={fit}")[1] > 5 * res
physical = ["synth.place=true", "synth.place.iterations=80", "synth.place.grid.density=8"]
placed = run("placed", *physical, "synth.place.virtual_clock_buffers.realize=false", f"synth.map.spef={untimed}", f"synth.place.spef={place}")
assert "*P clk I\n" in untimed.read_text() and "*P clk I\n" in place.read_text()
assert placed["parasitics"]["model"] == "placement_flute"
assert check(place)[0] == placed["parasitics"]["nets"]
global_only = run("global", *physical, f"synth.gr.spef={gr}")
assert global_only["parasitics"]["model"] == "global_route_gcell"
global_nets, expected_pairs = check(gr)
assert global_nets == global_only["parasitics"]["nets"] and expected_pairs


def gr_probe(name, *settings, restart=False):
    steps = ("--from", "global_router", "--until", "global_router") if restart else ("--until", "global_router")
    result = run(name, *physical, "synth.route=true", *settings, steps=steps)
    assert result["steps"]["stopped_after"] == "global_router"
    assert "detail_router.route" not in result["recipe"]
    work = root / name / "synth"
    report = work / "timing.json"
    assert str(report) in result["outputs"]
    design = json.loads(report.read_text())["designs"][0]
    assert design["parasitics"]["model"] == "global_route_gcell"
    summary = result["qor"]["place"]["global_route"]
    for metric in ("wns", "tns"):
        assert math.isclose(summary[metric + "_ps"], design[metric] * design["time_unit_ps"], abs_tol=1e-6)
    return summary["wns_ps"]


# A previous SPEF at the requested output path must not change the restart key.
checkpoint = root / "checkpoint.spef"
baseline = gr_probe("checkpoint", f"synth.gr.spef={checkpoint}")
assert check(checkpoint)[0]
checkpoint.write_text("stale output\n")
assert gr_probe("checkpoint", f"synth.gr.spef={checkpoint}", restart=True) == baseline
assert check(checkpoint)[0]
# A completed physical cache entry cannot supply the intermediate guides.
run("no_dump", *physical, "synth.route=true")
assert not (root / "no_dump/synth/route/route_timing.tsv").exists()
gr_probe("no_dump")
gr_probe("ot_probe", "synth.mapper=bsyn", "synth.timing.engine=opentimer")
run("untimed_probe", *physical, "synth.route=true", "synth.timing=false", f"synth.gr.spef={untimed}", steps=("--until", "global_router"))
assert check(untimed)[0] and not (root / "untimed_probe/synth/timing.json").exists()
# The per-metal profile must reach both estimates even without detailed routing.
metals = re.findall(r"^LAYER (\S+)\n  TYPE ROUTING ;\n.*?^  WIDTH (\S+) ;", (data / "tech.lef").read_text(), re.M | re.S)
assert metals
uncoupled = root / "uncoupled.json"
uncoupled.write_text(json.dumps({"layers": {
    layer: {"ground_ff_um": 0.1, "coupling_ff_um": 0.0}
    for layer, _ in metals
}}))
profile = f"synth.route.timing_coupling={uncoupled}"
# Change the extracted wires while keeping the placement and router priorities fixed.
assert not math.isclose(gr_probe("profile_probe", profile, f"synth.gr.spef={repeat}"), baseline)
for file in ("out.def", "preroute_slack.tsv"):
    assert (root / "checkpoint/synth/place" / file).read_bytes() == (root / "profile_probe/synth/place" / file).read_bytes()

# Tight timing exposes both negative slack and switching-window effects on the same wires.
original_sdc = sdc.read_text()
sdc.write_text("create_clock -name clk -period 0.045 [get_ports clk]\n")
with_si = gr_probe("si_probe", f"synth.gr.spef={checkpoint}")
si_network = checkpoint.read_bytes()
without_si = gr_probe("si_probe", f"synth.gr.spef={checkpoint}", "synth.route.timing_si=0", restart=True)
assert checkpoint.read_bytes() == si_network
assert with_si < 0 and not math.isclose(with_si, without_si), (with_si, without_si)
sdc.write_text(original_sdc)

plain_place = run("plain_place", *physical, profile, f"synth.place.spef={repeat}")
assert plain_place["parasitics"]["identity"] != placed["parasitics"]["identity"]
assert repeat.read_bytes() != place.read_bytes()
plain_gr = run("plain_gr", *physical, profile, f"synth.gr.spef={repeat}")
assert plain_gr["parasitics"]["identity"] != global_only["parasitics"]["identity"]
assert not check(repeat)[1]
final = run("route", *physical, "synth.route=true", f"lhd.synth.place.rcs={place}",
            f"lhd.synth.gr.spef={gr}", f"lhd.synth.dr.spef={dr}")
assert final["parasitics"]["model"] == "detailed_route_rcx"
assert not check(place)[1] and check(gr)[1]
assert place.read_bytes() != gr.read_bytes()
count, pairs = check(dr)
assert count == final["parasitics"]["nets"] and pairs
run("untimed_route", *physical, "synth.timing=false", "synth.route=true", f"synth.dr.spef={untimed}")
assert check(untimed)[1]
assert not (root / "untimed_route/synth/timing.json").exists()

# A small one-corner calibration deck in the test LEF's routing order.
rules = root / "test.rules"
with rules.open("w") as f:
    print("Extraction Rules for OpenRCX\nDensityModel 0", file=f)
    for i, (_, width) in enumerate(metals, 1):
        print(f"Metal {i} RESOVER 0\nDIST count 1 width {width}\n0 0 0 0.001\nEND DIST", file=f)
        print(f"Metal {i} OVER 0\nDIST count 2 width {width}\n0.1 0.0001 0.00002 0\n2 0 0.00005 0\nEND DIST", file=f)
    print("END DensityModel 0", file=f)
deck_syn = run("deck_syn", f"synth.rcx_rules={rules}", f"synth.map.spef={repeat}")
assert deck_syn["parasitics"]["model"] == "rcpred"
assert check(repeat)[0] == deck_syn["parasitics"]["nets"]
assert repeat.read_bytes() != syn.read_bytes()
deck_fit = json.loads((root / "deck_syn/synth/wire_fit.json").read_text())
assert deck_fit["k_turn"] == 1 and deck_fit["access_tracks"] == 4
# The mapping, too, works with the metal of the deck.
per_um = deck_fit["stretch"] * (1 / deck_fit["pitch_x_um"] + 1 / deck_fit["pitch_y_um"]) / 2
expected = [deck_fit["c_ff_per_track"] * per_um, deck_fit["r_ohm_per_track"] * per_um]
assert all(math.isclose(a, b, rel_tol=1e-3) for a, b in zip(wire("wire_deck", f"synth.rcx_rules={rules}"), expected)), expected
# Clock planning can use the same deck without requesting a signal SPEF.
run("deck_clock", *physical, "synth.clock.tree.rcx=true", f"synth.rcx_rules={rules}")
calibrated = run("deck", *physical, "synth.route=true", f"lhd.synth.rcx_rules={rules}",
                 f"synth.place.spef={place}", f"synth.gr.spef={gr}", f"synth.dr.spef={repeat}", debug="route-priorities,stage-timing")
seed = json.loads((root / "deck/synth/synthesis_timing.json").read_text())["designs"][0]
assert seed["parasitics"]["model"] == "lef_footprints", seed["parasitics"]
assert seed["setup_summary"]["clock_frequencies"]["clk"]["period_ps"] == 5000
assert seed["setup_summary"]["worst_setup"]["path"]
assert not (root / "deck_clock/synth/synthesis_timing.json").exists()
assert check(place)[0] and check(gr)[1] and check(repeat)[1]
assert calibrated["parasitics"]["model"] == "detailed_route_rcx"
assert calibrated["parasitics"]["identity"] != final["parasitics"]["identity"]


def pin_slacks(stage):
    path = root / "deck/synth" / stage / "route_timing.tsv"
    return {pin: float(slack) for pin, slack, *_ in (line.split("\t") for line in path.read_text().splitlines()[1:])}


placed, routed = pin_slacks("place"), pin_slacks("route")
assert placed.keys() == routed.keys() and placed != routed

# Reusing a workdir without debug output must retire both earlier timing dumps.
run("deck", *physical, "synth.route=true")
assert not (root / "deck/synth/synthesis_timing.json").exists()
assert not (root / "deck/synth/route/route_timing.tsv").exists()
assert (root / "deck/synth/place/route_timing.tsv").is_file()

# Separate regions can contain gates with the same local name. Flattening
# must preserve the scope on both, including when a register shadows a port.
source = root / "regions.v"
source.write_text("""
module chip(input clk, input [15:0] a, b, c, output reg [16:0] y, output reg p);
  reg [15:0] ra, rb, rc;
  wire [16:0] s = ra + rb + (rc ^ {rb[7:0], ra[15:8]});
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c;
    y <= s;
    p <= ^(s[15:0] & rc) | (ra == rb);
  end
endmodule
""")
# Compare the same netlist under both timers. Only the fast timer can
# select a different cover, run the backward timing search, or find out that
# a value with two loads needs no buffer where it enters a color. Here such a
# value enters once for each load.
mapping = ("synth.mapper=bsyn", "synth.covers=false", "synth.backsynth.search=off", "synth.boundary_bits=false")
fast = run("regions", *mapping, f"synth.map.spef={syn}")
opentimer = run("opentimer", *mapping, "synth.timing.engine=opentimer", f"synth.map.spef={repeat}")
assert opentimer["parasitics"]["model"] == "rcpred"
assert opentimer["parasitics"]["identity"] == fast["parasitics"]["identity"]

# A lowered register file has a separate instance-name table in Cgen.
source = root / "regfile.v"
source.write_text("""
module chip(input clk, we, input [4:0] r, w, input [7:0] d, output [7:0] y);
  reg [7:0] mem [0:31];
  always @(posedge clk) if (we) mem[w] <= d;
  assign y = mem[r];
endmodule
""")
regfile = run("regfile", "synth.memory=flops", f"synth.map.spef={repeat}")
assert check(repeat)[0] == regfile["parasitics"]["nets"]
assert "__lhdmem_" in repeat.read_text()

# A memory clock can be the only load. The data and enable nets keep their RC.
memory = ("synth.memory=sram", "synth.memory.max_bits=128", "synth.clock.gate=false")
ideal = run("sram_ideal", *memory, f"synth.map.spef={syn}")
real = run("sram_real", *memory, "synth.place.virtual_clock_buffers.realize=true", f"synth.map.spef={repeat}")
assert "*P clk I\n" not in syn.read_text() and ":clk I\n" not in syn.read_text()
assert "*P clk I\n" in repeat.read_text() and ":clk I\n" in repeat.read_text()
assert 0 < ideal["parasitics"]["nets"] == real["parasitics"]["nets"] - 1
