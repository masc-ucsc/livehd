#!/usr/bin/env python3
"""Check SPEF units, coupling, stage selection and unplaced prediction independence."""
import collections
import json
import math
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
data = Path("inou/lefdef/tests/data")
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


def run(name, *settings, steps=()):
    work = root / name
    cmd = ["lhd/lhd", "synth", str(source), "--top", "chip", "-q", "--workdir", str(work),
           "--set", f"synth.liberty={data}/sky130hd.lib",
           "--set", f"synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef"]
    if "synth.timing=false" not in settings:
        cmd.extend(["--set", f"synth.sdc={sdc}"])
    for setting in settings:
        cmd.extend(["--set", setting])
    if steps:
        cmd.remove("-q")
        cmd.extend(["--result-json", str(work.with_suffix(".json")), *steps])
    p = subprocess.run(cmd, text=True, capture_output=True)
    if p.returncode and steps and work.with_suffix(".json").exists():
        raise AssertionError(json.loads(work.with_suffix(".json").read_text()).get("error"))
    assert p.returncode == 0, p.stderr[-3000:]
    if steps:
        return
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
initial = run("mapped", f"lhd.synth.rcx={syn}")
assert initial["parasitics"]["model"] == "rcpred"
assert check(syn)[0] == initial["parasitics"]["nets"]
run("off", "synth.timing=false", f"synth.rcx={untimed}")
# Timing-driven mapping can select different buffers. Check each netlist
# independently and require repeatable estimates for the same mapped input.
assert check(untimed)[0] > 0
repeat = root / "repeat.spef"
run("repeat", f"synth.rcx={repeat}")
assert repeat.read_bytes() == syn.read_bytes()
fit = root / "slow.json"
fit.write_text('{"r_ohm_per_track":100}')
slow = run("slow", f"synth.wire_fit={fit}", f"synth.rcx={repeat}")
assert slow["setup_summary"]["worst_setup"]["slack_ps"] < initial["setup_summary"]["worst_setup"]["slack_ps"]
physical = ["synth.place=true", "synth.place.iterations=80", "synth.place.grid.density=8"]
placed = run("placed", *physical, f"synth.place.rcx={place}")
assert placed["parasitics"]["model"] == "placement_flute"
assert check(place)[0] == placed["parasitics"]["nets"]
global_only = run("global", *physical, f"synth.gr.rcx={gr}")
assert global_only["parasitics"]["model"] == "global_route_gcell"
global_nets, expected_pairs = check(gr)
assert global_nets == global_only["parasitics"]["nets"] and expected_pairs
# A previous SPEF at the requested output path must not change the restart key.
checkpoint = root / "checkpoint.spef"
run("checkpoint", *physical, "synth.route=true", f"synth.gr.rcx={checkpoint}", steps=("--until", "global_router"))
assert check(checkpoint)[0]
checkpoint.write_text("stale output\n")
run("checkpoint", *physical, "synth.route=true", f"synth.gr.rcx={checkpoint}", steps=("--from", "global_router", "--until", "global_router"))
assert check(checkpoint)[0]
# The per-metal profile must reach both estimates even without detailed routing.
uncoupled = root / "uncoupled.json"
uncoupled.write_text(json.dumps({"layers": {
    layer: {"ground_ff_um": 0.1, "coupling_ff_um": 0.0}
    for layer in ["li1", "met1", "met2", "met3", "met4", "met5"]
}}))
profile = f"synth.route.timing_coupling={uncoupled}"
plain_place = run("plain_place", *physical, profile, f"synth.place.rcx={repeat}")
assert plain_place["parasitics"]["identity"] != placed["parasitics"]["identity"]
assert repeat.read_bytes() != place.read_bytes()
plain_gr = run("plain_gr", *physical, profile, f"synth.gr.rcx={repeat}")
assert plain_gr["parasitics"]["identity"] != global_only["parasitics"]["identity"]
assert not check(repeat)[1]
final = run("route", *physical, "synth.route=true", f"lhd.synth.place.rcs={place}",
            f"lhd.synth.gr.rcx={gr}", f"lhd.synth.dr.rcx={dr}")
assert final["parasitics"]["model"] == "detailed_route_rcx"
assert not check(place)[1] and check(gr)[1]
assert place.read_bytes() != gr.read_bytes()
count, pairs = check(dr)
assert count == final["parasitics"]["nets"] and pairs
run("untimed_route", *physical, "synth.timing=false", "synth.route=true", f"synth.dr.rcx={untimed}")
assert check(untimed)[1]
assert not (root / "untimed_route/synth/timing.json").exists()

# A small one-corner calibration deck in the test LEF's routing order.
rules = root / "test.rules"
with rules.open("w") as f:
    print("Extraction Rules for OpenRCX\nDensityModel 0", file=f)
    for i, width in enumerate((.17, .14, .14, .30, .30, 1.60), 1):
        print(f"Metal {i} RESOVER 0\nDIST count 1 width {width}\n0 0 0 0.001\nEND DIST", file=f)
        print(f"Metal {i} OVER 0\nDIST count 2 width {width}\n0.1 0.0001 0.00002 0\n2 0 0.00005 0\nEND DIST", file=f)
    print("END DensityModel 0", file=f)
deck_syn = run("deck_syn", f"synth.rcx_rules={rules}", f"synth.rcx={repeat}")
assert deck_syn["parasitics"]["model"] == "rcpred"
assert check(repeat)[0] == deck_syn["parasitics"]["nets"]
assert repeat.read_bytes() != syn.read_bytes()
deck_fit = json.loads((root / "deck_syn/synth/wire_fit.json").read_text())
assert deck_fit["k_turn"] == 1 and deck_fit["access_tracks"] == 4
calibrated = run("deck", *physical, "synth.route=true", f"lhd.synth.rcx_rules={rules}",
                 f"synth.place.rcx={place}", f"synth.gr.rcx={gr}", f"synth.dr.rcx={repeat}")
assert check(place)[0] and check(gr)[1] and check(repeat)[1]
assert calibrated["parasitics"]["model"] == "detailed_route_rcx"
assert calibrated["parasitics"]["identity"] != final["parasitics"]["identity"]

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
fast = run("regions", f"synth.rcx={syn}")
opentimer = run("opentimer", "synth.timing.engine=opentimer", f"synth.rcx={repeat}")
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
regfile = run("regfile", "synth.memory=flops", f"synth.rcx={repeat}")
assert check(repeat)[0] == regfile["parasitics"]["nets"]
assert "__lhdmem_" in repeat.read_text()
