#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Two live output lanes, physical pin counts and exported connectivity after cache replay."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

root = Path(os.environ["TEST_TMPDIR"])
base = Path("inou/prp/tests/abc/test.lib").read_text()
lib = root / "pairs.lib"
pairs = [("ND2MB2", "&"), ("NR2MB2", "|")]
extra = ""
for name, op in pairs:
    extra += f"cell({name}) {{ area : 2;\n"
    for pin in "ABCD":
        extra += f"pin({pin}) {{direction : input; capacitance : 1;}}\n"
    for y, a, b in [("Z0", "A", "B"), ("Z1", "C", "D")]:
        extra += f'pin({y}) {{ direction : output; function : "!({a}{op}{b})"; }}\n'
    extra += "}\n"
lib.write_text(base[:base.rfind("}")] + extra + "}\n")

for name, op in pairs:
    # A common XOR consumer keeps the pair in one color. Preserve each independent result too.
    rtl = root / (name + ".v")
    rtl.write_text(f"module both(input a,b,c,d,output x,y,z); assign x=~(a{op}b); assign y=~(c{op}d); assign z=x^y; endmodule\n")
    net = root / (name + ".mapped.v")
    work = root / name
    for enabled in ("false", "true", "true"):
        cmd = ["lhd/lhd", "synth", str(rtl), "--top", "both", "--workdir", str(work), "--set", f"synth.liberty={lib}",
               "--set", "synth.timing=false", "--set", "synth.mapper=bsyn",
               "--set", f"synth.tmap_pairs={enabled}", "--set", "synth.fanout.audit=true", "--emit", f"verilog:{net}", "-q"]
        subprocess.run(cmd, check=True)
        text = net.read_text()
        report = json.loads((work / "synth/fanout.json").read_text())
        assert report["checked"]["over"] == report["unresolved"] == report["multiple_driver"] == 0, report
        outputs = [n for n in report["nets"] if n["type"] == name]
        if enabled == "false":
            assert not outputs and name not in text
            continue
        assert len(outputs) == 2 and all(n["loads"] == len(n["sinks"]) == 2 for n in outputs), outputs
        assert len({n["driver"].rsplit(".", 1)[0] for n in outputs}) == 1, outputs
        instances = re.findall(rf"^{name}\s+\w+\s*\((.*?)\);", text, re.M | re.S)
        assert len(instances) == 1, text
        ports = dict(re.findall(r"\.(\w+)\((\w+)\)", instances[0]))
        assert ports["Z0"] != ports["Z1"], ports
        # The XOR reads the nets of both ports, so each of these has a buffer.
        buffers = {}
        for connections in re.findall(r"^BUFx1\s+\w+\s*\((.*?)\);", text, re.M | re.S):
            pins = dict(re.findall(r"\.(\w+)\((\w+)\)", connections))
            buffers[pins["Y"]] = pins["A"]
        assert len(buffers) == 2, text
        for i in range(16):
            inputs = {pin: (i >> k) & 1 for k, pin in enumerate("abcd")}
            combine = (lambda a, b: 1 - (a & b)) if op == "&" else (lambda a, b: 1 - (a | b))
            values = {ports[out]: combine(inputs[ports[a]], inputs[ports[b]]) for out, a, b in [("Z0", "A", "B"), ("Z1", "C", "D")]}
            for out, a, b in [("x", "a", "b"), ("y", "c", "d")]:
                wire = re.search(rf"assign {out} = (\w+);", text).group(1)
                assert values[buffers[wire]] == combine(inputs[a], inputs[b]), (i, text)

# Exercise the production Liberty reader, cut selection, STA and Verilog writer together.
# With the last arc absent, the same wide function must fall back to narrower gates.
for name, width, groups in [("AO2222", 2, 4), ("AOI333", 3, 3)]:
    pins = "abcdefghi"[:width * groups]
    terms = ["(" + "&".join(pins[i:i + width]) + ")" for i in range(0, len(pins), width)]
    expr = ("!" if name == "AOI333" else "") + "(" + "|".join(terms) + ")"
    rtl = root / (name + ".v")
    rtl.write_text(f"module wide(input {','.join(pins)}, output y); assign y={expr.replace('!', '~')}; endmodule\n")
    work = root / name
    net = root / (name + ".mapped.v")
    for variant in ("missing_input", "missing_fall", "full"):
        complete = variant == "full"
        related = " ".join(pins[:-1] if variant == "missing_input" else pins).upper()
        inputs = "".join(f"pin({pin}) {{ direction : input; capacitance : 1; }}\n" for pin in pins.upper())
        cell = f'''cell({name}) {{
  area : 1;
  {inputs}
  pin(Y) {{ direction : output; function : "{expr.upper()}";
    timing() {{ related_pin : "{related}";
      cell_rise(scalar){{values("0.1");}} cell_fall(scalar){{values("0.1");}}
      rise_transition(scalar){{values("0.1");}} fall_transition(scalar){{values("0.1");}}
    }}
  }}
}}
'''
        if variant == "missing_fall":
            cell = cell.replace('fall_transition(scalar){values("0.1");}', '')
        lib.write_text(base[:base.rfind("}")] + cell + "}\n")
        subprocess.run(["lhd/lhd", "synth", str(rtl), "--top", "wide", "--workdir", str(work), "--set", f"synth.liberty={lib}",
                        "--set", "synth.mapper=bsyn", "--set", "synth.covers=false",
                        "--set", "synth.timing=true", "--set", "synth.fanout.audit=true", "--emit", f"verilog:{net}", "-q"], check=True)
        text = net.read_text()
        instances = re.findall(rf"^{name}\s+\w+\s*\((.*?)\);", text, re.M | re.S)
        assert len(instances) == int(complete), text
        if not complete:
            continue
        ports = dict(re.findall(r"\.(\w+)\((\w+)\)", instances[0]))
        assert sorted(ports[p] for p in pins.upper()) == list(pins), ports
        assert f"assign y = {ports['Y']};" in text, text

        def evaluate(bits):
            value = any(all(bits[i:i + width]) for i in range(0, len(bits), width))
            return not value if name == "AOI333" else value

        for i in range(1 << len(pins)):
            bits = {p: (i >> k) & 1 for k, p in enumerate(pins)}
            assert evaluate([bits[ports[p]] for p in pins.upper()]) == evaluate(list(bits.values())), (i, ports)

# Pair the same logic with a physical footprint and per-lane arcs. Each output
# drives a different top port and one XOR pin through placement and DEF export.
data = Path("inou/lefdef/tests/data")
sky = (data / "sky130hd.lib").read_text()
for name, op in pairs:
    lef = root / (name + ".lef")
    extra = f"cell({name}) {{ area : 6.256;\n"
    shape = f"MACRO {name}\n  CLASS CORE ;\n  ORIGIN 0 0 ;\n  SIZE 2.300 BY 2.720 ;\n  SYMMETRY X Y ;\n  SITE unithd ;\n"
    for i, pin in enumerate(["A", "B", "Z0", "C", "D", "Z1"]):
        direction = "OUTPUT" if pin.startswith("Z") else "INPUT"
        # Center each pin on a li1 track. A and Z1 share a column on separate rows.
        x = .13 + (i % 5) * .46
        y = .85 if i < 3 else 1.87
        shape += (f"  PIN {pin}\n    DIRECTION {direction} ;\n    USE SIGNAL ;\n    PORT\n      LAYER li1 ;\n"
                  f"      RECT {x:.3f} {y - .19:.3f} {x + .2:.3f} {y + .19:.3f} ;\n    END\n  END {pin}\n")
        if direction == "INPUT":
            extra += f"pin({pin}) {{ direction : input; capacitance : 0.001; }}\n"
    for y, a, b in [("Z0", "A", "B"), ("Z1", "C", "D")]:
        extra += f'pin({y}) {{ direction : output; function : "!({a}{op}{b})";\n'
        for pin in (a, b):
            extra += f'''timing() {{ related_pin : "{pin}"; timing_sense : negative_unate;
  cell_rise(scalar){{values("0.02");}} cell_fall(scalar){{values("0.02");}}
  rise_transition(scalar){{values("0.02");}} fall_transition(scalar){{values("0.02");}} }}
'''
        extra += "}\n"
    lib.write_text(sky[:sky.rfind("}")] + extra + "}\n}\n")
    lef.write_text("VERSION 5.8 ;\n" + shape + f"END {name}\nEND LIBRARY\n")
    work = root / ("placed_" + name)
    net = root / (name + ".placed.v")
    cmd = ["lhd/lhd", "synth", str(root / (name + ".v")), "--top", "both", "--workdir", str(work), "--set", f"synth.liberty={lib}",
           "--set", "synth.rcx_rules=",
           "--set", f"synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}", "--set", "synth.place=true", "--set", "synth.place.iterations=20",
           "--set", "synth.place.grid.density=8", "--set", "synth.place.timing_driven=false", "--set", "synth.place.legalize=true",
           "--set", "synth.tmap_pairs=true", "--set", "synth.mapper=bsyn", "--set", "synth.covers=false",
           "--set", "synth.fanout.audit=true", "--emit", f"verilog:{net}", "-q"]
    result = json.loads(subprocess.check_output(cmd))
    assert result["qor"]["place"]["legal"], result["qor"]["place"]
    placed = work / "synth/place"
    frame = (placed / "out.def").read_text()
    instances = re.findall(rf"^- (\w+) {name} \+ PLACED", frame, re.M)
    assert len(instances) == 1, frame
    inst = instances[0]
    assert f"{name} {inst}(" in net.read_text()
    report = json.loads((placed / "fanout.json").read_text())
    lanes = [n for n in report["nets"] if n["driver"].startswith(inst + ":")]
    assert {n["driver"] for n in lanes} == {inst + ":Z0", inst + ":Z1"}, lanes
    assert len({n["net"] for n in lanes}) == 2 and all(n["drivers"] == 1 and n["loads"] == 2 for n in lanes), lanes
    assert report["over"] == report["unresolved"] == 0, report

    # A legal placement can still leave one lane inaccessible. Check actual wires on both outputs.
    routed = root / ("routed_" + name)
    cmd[cmd.index("--workdir") + 1] = str(routed)
    route = json.loads(subprocess.check_output(cmd + ["--set", "synth.route=true"]))["qor"]["place"]["route"]
    assert route["complete"] and not route["unrouted"] and not route["findings"], route
    detail = (routed / "synth/route/routed.def").read_text()
    assert re.findall(rf"^- (\w+) {name} \+ PLACED", detail, re.M) == [inst], detail
    audit = json.loads((routed / "synth/place/fanout_routed.json").read_text())
    assert audit["passes"] and audit["stage"] == "routed", audit
    for lane in lanes:
        assert lane in audit["nets"], lane
        pin = lane["driver"].split(":")[1]
        assert re.search(rf"^- {lane['net']} [^;]*\( {inst} {pin} \)[^;]*\+ ROUTED", detail, re.M), detail

# Only one spare cell. The ordinary route uses it as a repeater on a one-reader net.
# A characterized primary input makes the timing cost of its eleven readers visible.
fork = root / "fork.lib"


def fork_lib(mixed):
    cells = sky
    if mixed:
        # Price the XOR above the distribution tree so duplicating it cannot
        # eliminate the complementary fork this fixture needs to exercise.
        cells, count = re.subn(r'(cell\s*\(\s*"?sky130_fd_sc_hd__xor2_1"?\s*\)\s*\{[\s\S]*?area\s*:\s*)[0-9.]+', r'\g<1>18', cells)
        assert count == 1
        # Keep a live inverter instead of absorbing the negative phase into the readers.
        cells = re.sub(r'cell\s*\(\s*"?sky130_fd_sc_hd__(?:nor2_|nand2b_|or2_|xnor2_)[^)]*\)\s*\{',
                       lambda m: m[0] + "\n    dont_use : true;", cells)
    extra = 'cell(FORK) { area: 3.7536; pin(A) {direction: input; capacitance: 0.001;} '
    for pin in ("X", "Z"):
        fn, sense = ("!A", "negative_unate") if mixed and pin == "Z" else ("A", "positive_unate")
        extra += (f'pin({pin}) {{direction: output; max_fanout: 4; function: "{fn}"; '
                  f'timing() {{ related_pin: "A"; timing_sense: {sense}; ')
        for arc in ("cell_rise", "cell_fall", "rise_transition", "fall_transition"):
            extra += f'{arc}(scalar) {{values("0.01");}} '
        extra += "}}"
    fork.write_text(cells[:cells.rfind("}")] + extra + "}\n}\n")


base = "sky130_fd_sc_hd__buf_1"
source = (data / "sky130hd.lef").read_text()
start = source.index("MACRO " + base + "\n")
shape = source[start:source.index("  OBS", start)].replace(base, "FORK")
lef = root / "fork.lef"
lef.write_text("VERSION 5.8 ;\n" + shape + """  PIN Z
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER li1 ;
      RECT 0.570 0.640 0.810 1.060 ;
    END
  END Z
END FORK
END LIBRARY
""")
rtl = root / "fanout.v"
rtl.write_text("module both(input a, input [10:0] b, output [10:0] y); assign y={11{a}}^b; endmodule\n")
sdc = root / "fanout.sdc"
sdc.write_text("""create_clock -name virtual -period 5
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_driving_cell -lib_cell sky130_fd_sc_hd__buf_1 -pin X [get_ports a]
""")


def ports(body):
    return dict(re.findall(r"\.(\w+)\((\w+)\)", body))


def verify_readers(text, wires, mixed):
    bits = {name: int(index) for name, index in re.findall(r"assign (\w+) = b\[(\d+)\];", text)}
    gate, out = ("nand2", "Y") if mixed else ("xor2", "X")
    if mixed:
        source = re.findall(r"^sky130_fd_sc_hd__xor2_\d+ \w+\((.*?)\);", text, re.M | re.S)
        assert len(source) == 1 and ports(source[0])["X"] == wires["A"], text
        assert {ports(source[0])["A"], ports(source[0])["B"]} == {"a", "c"}, text
    else:
        assert wires["A"] == "a", wires
    results = {}
    counts = {"X": 0, "Z": 0}
    for body in re.findall(rf"^sky130_fd_sc_hd__{gate}_\d+ \w+\((.*?)\);", text, re.M | re.S):
        pins = ports(body)
        bit, branch = pins["A"], pins["B"]
        if bit not in bits:
            bit, branch = branch, bit
        index = bits[bit]
        if mixed:
            assert branch == wires["Z" if index < 4 else "X"], (index, branch, wires)
        else:
            assert branch in (wires["X"], wires["Z"], "a"), branch
        for pin in counts:
            counts[pin] += branch == wires[pin]
        results[pins[out]] = index
    assert counts == {"X": 4, "Z": 4}, counts
    concat = re.search(r"assign (\w+) = \{([^}]+)\};", text)
    assert concat and f"assign y = {concat[1]};" in text, text
    assert [results[name.strip()] for name in concat[2].split(",")] == list(reversed(range(8 if mixed else 11))), text


for mixed in (False, True):
    fork_lib(mixed)
    if mixed:
        rtl.write_text("module both(input a,c, input [7:0] b, output [7:0] y); wire u=a^c; "
                       "assign y=~({{4{u}},{4{~u}}}&b); endmodule\n")
    previous = None
    for enabled in ("false", "true", "true"):
        work = root / f"fork_{mixed}_{enabled}"
        net = root / "fork.v"
        report = root / "fork.json"
        options = [f"synth.liberty={fork}", "synth.rcx_rules=", f"synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}", f"synth.sdc={sdc}",
                   "synth.mapper=bsyn", "synth.covers=false", "synth.backsynth.virtual_buffers=true", "synth.backsynth.rounds=0", f"synth.tmap_pairs={enabled}",
                   "synth.fanout.max=4", "synth.fanout.audit=true", "synth.place=true", "synth.place.core_margin_tracks=3", "synth.place.utilization=0.40", "synth.route=true",
                   "synth.place.iterations=20", "synth.place.grid.density=8", "synth.place.timing_driven=false", "synth.place.legalize=true",
                   "synth.place.io_resynth=0", "synth.place.growth=0", f"synth.place.growth.electrical={0.35 if mixed else 0.10}",
                   f"synth.place.legroute.tile_rows={4 if mixed else 8}", "synth.place.legroute.tile_flops=8"]
        cmd = ["lhd/lhd", "synth", str(rtl), "--top", "both", "--workdir", str(work), "--emit", f"verilog:{net}",
               "--result-json", str(report), "--stats"] + [arg for opt in options for arg in ("--set", opt)]
        subprocess.run(cmd, check=True)
        result = json.loads(report.read_text())
        route = result["qor"]["place"]["route"]
        assert route["complete"] and not route["findings"] and not route["unrouted"], route
        audit = json.loads((work / "synth/place/fanout_routed.json").read_text())
        # A route can have a jog or stub on every net. Even with no direct pin
        # landings in the router response, the routed DEF must suffice for RC.
        assert route["rc_extracted_nets"] == len(audit["nets"]) and route["rc_estimated_nets"] == 0, route
        loads = {n["driver"]: n["loads"] for n in audit["nets"]}
        text = net.read_text()
        if enabled == "false":
            assert "FORK " not in text, text
            if mixed:
                assert audit["passes"] and "__inv_1 " in text and "__buf_1 " in text, text
            else:
                assert loads["a"] == 11 and audit["over"] == 1, audit
            continue
        detail = (work / "synth/route/routed.def").read_text()
        if previous is None:
            assert "global_router.realize_buffers.paired=1" in result["recipe"], result["recipe"]
        else:
            assert previous == (text, detail), "fork connectivity changed on replay"
        previous = (text, detail)
        assert audit["passes"] and (mixed or loads["a"] == 4), audit
        packed = re.findall(r"^FORK (\w+)\((.*?)\);", text, re.M | re.S)
        assert len(packed) == 1, text
        inst, body = packed[0]
        wires = ports(body)
        assert wires["X"] != wires["Z"], wires
        assert re.findall(r"^- (\w+) FORK \+ PLACED", detail, re.M) == [inst], detail
        verify_readers(text, wires, mixed)
        for pin in ("X", "Z"):
            assert loads[inst + ":" + pin] == 4, loads
            assert re.search(rf"^- \w+ \( {inst} {pin} \)[^;]*\+ ROUTED", detail, re.M), detail

# Realize all three distributions in one export. The primary clock stops at the ICG.
source = root / "clockenable.sv"
source.write_text("""module clockenable(input clk, rst_n, en, share, input [59:0] d, output reg [59:0] q);
  always @(posedge clk or negedge rst_n) begin
    if (!rst_n) q <= 0;
    else if (en) q <= d ^ {60{share}};
  end
endmodule
""")
work = root / "clockenable"
subprocess.run(["lhd/lhd", "synth", str(source), "--top", "clockenable", "--workdir", str(work),
                "--set", "synth.liberty=lhd/tests/abc_icg_q.lib", "--set", "synth.timing=false", "--set", "synth.covers=false",
                "--set", "synth.place.virtual_data_buffers.realize=true",
                "--set", "synth.fanout.audit=true", "--emit", f"verilog:{work}/mapped.v", "-q"], check=True)
audit = json.loads((work / "synth/fanout.json").read_text())
assert audit["checked"]["over"] == audit["unresolved"] == 0, audit["checked"]
assert [(n["role"], n["limit"], n["budget"], n["loads"]) for n in audit["nets"] if n["driver"] == "clk"] == [("clock", 0, 24, 1)]
assert [(n["limit"], n["loads"]) for n in audit["nets"] if n["kind"] == "icg"] == [(24, 3)]
for role, limit in [("data", 48), ("reset", 32), ("clock", 24)]:
    stages = [n for n in audit["nets"] if n["kind"] == "buffer" and n["role"] == role]
    assert stages and all(n["limit"] == limit and n["loads"] <= limit for n in stages), (role, stages)

# Same 32 data loads and 33 clock loads, with either four occurrences of a
# shared definition or a single inlined region. Count pins on every stage.
branches = root / "branches.v"
branches.write_text("""module lane(input clk, rst_n, s, input [7:0] d, output reg [7:0] q);
  always @(posedge clk or negedge rst_n) begin
    if (!rst_n) q <= 0;
    else q <= d ^ {8{s}};
  end
endmodule
module branches(input clk, rst_n, a, b, input [31:0] d, output [31:0] q);
  reg s;
  always @(posedge clk) s <= a & b;
  for (genvar i=0; i<4; i=i+1)
    lane u(clk,rst_n,s,d[8*i+:8],q[8*i+:8]);
endmodule
""")
library = Path("lhd/tests/abc_icg_q.lib")
caps = {"data": 4, "reset": 6, "clock": 3}
# Keep gate inference fixed so only the reuse threshold changes the partition.
partitions = []
for threshold in (0, 500):
    work = root / f"branches{threshold}"
    command = ["lhd/lhd", "synth", str(branches), "--top", "branches", "--workdir", str(work),
               "--set", "synth.timing=false", "--set", "synth.covers=false", "--set", "synth.clock.gate_min_bits=16", "--set", f"color.reuse_min_ge={threshold}",
               "--set", "synth.fanout.max=4", "--set", "synth.fanout.reset_max=6", "--set", "synth.fanout.clock_max=3",
               "--result-json", str(root / "result.json"), "-q"]
    subprocess.run(command + ["--set", f"synth.liberty={library}", "--set", "synth.fanout.audit=true"], check=True)
    partitions.append(json.loads((root / "result.json").read_text())["qor"]["abc"]["total"]["regions"])
    audit = json.loads((work / "synth/fanout.json").read_text())
    assert audit["checked"]["over"] == audit["unresolved"] == audit["multiple_driver"] == audit["undriven"] == 0
    assert {n["role"] for n in audit["nets"]} == caps.keys()
    assert [n["driver"] for n in audit["nets"] if n["role"] == "clock"] == ["clk"]
    for n in audit["nets"]:
        cap = caps[n["role"]]
        assert len(n["sinks"]) == n["loads"], n
        if n["role"] == "clock":
            assert n["virtual"] and n["limit"] == 0 and n["budget"] == cap and n["loads"] == 33, n
        else:
            assert n["limit"] == cap and n["loads"] <= cap, n
        if n["crossing"]:
            assert n["remote"] + n["local"] == n["loads"]
            assert all(level["loads"] <= level["drivers"] * cap for level in n["levels"])
            if n["boundary"] == "driver":
                assert all(level["context"] == n["context"] for level in n["levels"])
    assert bool(audit["color_fanout"]["broadcast"]) == (threshold == 0)
assert partitions[0] > partitions[1] == 1, partitions

# Four ICG inputs exceed the primary clock budget. Only their outputs get trees.
banks = root / "banks.v"
banks.write_text("""module banks(input clk, input [3:0] en, input [31:0] d, output reg [7:0] q0,q1,q2,q3);
  always @(posedge clk) if (en[0]) q0 <= d[7:0];
  always @(posedge clk) if (en[1]) q1 <= d[15:8];
  always @(posedge clk) if (en[2]) q2 <= d[23:16];
  always @(posedge clk) if (en[3]) q3 <= d[31:24];
endmodule
""")
work = root / "banks"
command = ["lhd/lhd", "synth", str(banks), "--top", "banks", "--workdir", str(work),
           "--set", "synth.covers=false", "--set", "synth.fanout.clock_max=3",
           "--result-json", str(root / "result.json"), "-q"]
# An SDC enables the BSYN cache that restores finished modules before building trees.
sdc = root / "banks.sdc"
sdc.write_text("create_clock -name clk -period 3 [get_ports clk]\n")
spef = root / "banks.spef"
export = [*command, "--set", f"synth.sdc={sdc}", "--set", f"synth.liberty={library}",
          "--set", "synth.fanout.audit=true", "--set", f"synth.map.spef={spef}"]
subprocess.run(export, check=True)
audit = json.loads((work / "synth/fanout.json").read_text())
clocks = [n for n in audit["nets"] if n["role"] == "clock"]
primary, = [n for n in clocks if n["kind"] == "input"]
assert primary["virtual"] and primary["limit"] == 0 and primary["budget"] == 3 and primary["loads"] == 4, primary
gates = [n for n in clocks if n["kind"] == "icg"]
assert len(gates) == 4 and {s["pin"] for s in primary["sinks"]} == {n["driver"].rsplit(".", 1)[0] + ".CLK" for n in gates}
assert all(not n["virtual"] and n["loads"] <= n["limit"] == 3 for n in clocks if n["kind"] != "input")
assert sum(n["loads"] for n in clocks if n["kind"] == "buffer") == 32
text = spef.read_text()
assert "*P clk I\n" not in text and text.count(":CLK I\n") == 32
assert text.count(":GCLK O\n") == text.count(":GATE I\n") == 4

# Reuse the workdir so each change also checks invalidation. Clock realization
# must still build a primary tree when the user leaves data inputs virtual.
for mode, data_mode, gated_cap in (("true", "false", "auto"), ("false", "true", "auto"), ("auto", "true", "auto"),
                                   ("false", "false", "3"), ("auto", "false", "0"), ("true", "true", "0")):
    subprocess.run([*export, "--set", f"synth.place.virtual_clock_buffers.realize={mode}",
                    "--set", f"synth.clock.icg_fanout={gated_cap}",
                    "--set", f"synth.place.virtual_data_buffers.realize={data_mode}"], check=True)
    report = json.loads((work / "synth/fanout.json").read_text())
    nets = [n for n in report["nets"] if n["role"] == "clock"]
    source_net, = [n for n in nets if n["kind"] == "input"]
    assert report["checked"]["over"] == 0 and source_net["virtual"] == (mode != "true")
    text = spef.read_text()
    assert ("*P clk I\n" in text) == (mode == "true")
    assert text.count(":GATE I\n") == 4
    assert text.count(":GCLK O\n") == (0 if gated_cap == "0" else 4)
    assert text.count(":CLK I\n") == (4 if mode == "true" else 0) + (32 if gated_cap != "0" else 0)
    if mode != "true":
        assert source_net == primary, source_net
    if gated_cap == "0":
        assert all(n["virtual"] and n["loads"] == 8 for n in nets if n["kind"] == "icg")
        assert any(n["kind"] == "buffer" for n in nets) == (mode == "true")
    elif mode == "true":
        assert all(n["loads"] <= n["limit"] == 3 and not n["virtual"] for n in nets), nets
    else:
        assert nets == clocks

# Without a legal buffer, the gated clocks still fail even with reporting disabled.
command += ["--set", "synth.timing=false"]
no_buf = root / "no_buffer.lib"
text = library.read_text()
no_buf.write_text(text[:text.index("  cell(BUFx1)")] + text[text.index("  cell(NAND2x1)"):])
failed = subprocess.run(command + ["--set", f"synth.liberty={no_buf}"], capture_output=True)
assert failed.returncode != 0
error = json.loads((root / "result.json").read_text())["error"]["message"]
assert any(f"clock driver '{n['driver']}'" in error for n in gates), error
assert "synthesis color fanout" in error and "8 loads" in error and "limit 3" in error, error

# The escape hatch is exclusive to Bazel's debug configuration.
inspection = subprocess.run(command + ["--set", f"synth.liberty={no_buf}", "--set", "synth.debug_colors=true"], capture_output=True)
if sys.argv[1:] == ["debug"]:
    assert inspection.returncode == 0, inspection.stderr
else:
    assert inspection.returncode == 2, inspection.stderr
    assert "only available in a debug build" in json.loads((root / "result.json").read_text())["error"]["message"]
