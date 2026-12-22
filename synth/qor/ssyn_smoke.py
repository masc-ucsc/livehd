# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Exercise SSyn through the CLI, including hierarchy and the zero-window control."""

import json
import os
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("tech/lhdfake2n/base/cells.lib")
sdc = root / "timing.sdc"
sdc.write_text("""create_clock -name virtual -period 1.0
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
""")


def run(label, *args):
    report = root / f"{label}.json"
    cmd = ["lhd/lhd", *args, "--workdir", root / label, "--result-json", report, "-q"]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    assert proc.returncode == 0, (label, proc.stderr[-1200:], report.read_text()[-1200:] if report.exists() else "")
    return json.loads(report.read_text())


def synth(label, source, *opts, mapper="ssyn", mapped=True):
    path = root / f"{label}.v"
    options = ["--set", "synth.input_mapped=true", "--set", "compile.slang.liberty_cells=true"] if mapped else []
    result = run(label, "synth", source, "--top", "top", "--set", f"synth.mapper={mapper}", "--set", f"synth.liberty={lib}",
                 "--set", f"synth.sdc={sdc}", "--emit", f"verilog:{path}", *options, *opts)
    return result["qor"], path


def prove(path, reference):
    ref = reference if reference.suffix == ".prp" else f"verilog:{reference}"
    proof = run(path.stem + "_proof", "lec", "--impl", f"verilog:{path}", "--ref", ref, "--top", "top",
                "--lib", f"lg:{root}/cells", "--set", "formal.effort=proof")
    assert proof["lec"]["verdict"] == "proven-full", proof["lec"]


run("models", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells")
rtl = root / "rtl.v"
rtl.write_text("module top(input a,b,c,output y); assign y=(a^b)&c; endmodule\n")
native, base = synth("native", rtl, mapper="usyn", mapped=False)
zero, unchanged = synth("zero", rtl, "--set", "synth.ssyn.windows=0", mapped=False)
assert unchanged.read_bytes() == base.read_bytes()
assert zero["ssyn"] == {"windows": 0, "calls": 0, "commits": 0}
for field in ("area", "wns", "tns", "cells"):
    assert zero["sta"]["designs"][0][field] == native["sta"]["designs"][0][field], field

# Disable only the late SAT trials. The direct path must still optimize the
# AIG and bind its cuts once, without running endpoint search or a second cover.
direct, initial = synth("aig", rtl, "--set", "synth.ssyn.calls=0", mapped=False)
assert direct["abc"]["mapper"] == "ssyn" and "usyn" not in direct
assert direct["ssyn"] == zero["ssyn"]
phases = [p["name"] for p in json.loads((root / "aig.json").read_text())["phases"]]
assert phases.count("synth.ssyn.aig") == 1 and "pass.usyn" not in phases and "synth.ssyn" not in phases, phases
prove(initial, rtl)

# Every cell can root a window here, in the order of the proposal stages.
staged = ["--set", "synth.ssyn.search=staged", "--set", "synth.ssyn.cones=false"]

# The shared value exits via q and feeds the other output through an internal gate.
repeat = root / "repeat.v"
repeat.write_text("""module leaf(input a,b,c, output o,q);
wire x,y;
XNOR2 first(.A(a),.B(b),.Y(x));
I32 invert(.A(x),.Y(y));
I32 restore(.A(y),.Y(q));
NAND2 last(.A(y),.B(c),.Y(o));
endmodule
module top(input a,b,c,d,output x,y,z,t,s,u);
leaf one(.a(a),.b(b),.c(c),.o(x),.q(y));
leaf two(.a(d),.b(a),.c(c),.o(z),.q(t));
HA pair(.A(a),.B(b),.S(s),.CO(u));
endmodule
""")
options = [*staged, "--set", "synth.ssyn.windows=2", "--set", "synth.ssyn.slots=5", "--set", "synth.ssyn.calls=30"]
a, serial = synth("serial", repeat, *options, "--set", "lhd.jobs=1")
b, parallel = synth("parallel", repeat, *options, "--set", "lhd.jobs=4")
assert serial.read_bytes() == parallel.read_bytes()
assert a["ssyn"]["after"] == b["ssyn"]["after"]
assert a["ssyn"]["calls"] <= 30
windows = a["ssyn"]["search"]
assert sorted((w["cells"], w["outputs"], w["instances"]) for w in windows) == [(1, 2, 1), (4, 2, 2)], windows
assert all(w["free_solves"] for w in windows)
prove(serial, repeat)

# This feed-forward path leaves the leaf and returns through another input.
# Combining its two inverters into one window could create a cycle.
reentry = root / "reentry.v"
reentry.write_text("""module leaf(input a,b,output x,y);
I32 first(.A(a),.Y(x));
I32 second(.A(b),.Y(y));
endmodule
module top(input a,output x,y);
wire feed;
leaf one(.a(a),.b(feed),.x(x),.y(y));
I32 outside(.A(x),.Y(feed));
endmodule
""")
r, result = synth("convex", reentry, *staged, "--set", "synth.ssyn.slots=3", "--set", "synth.ssyn.windows=3")
assert sorted(w["cells"] for w in r["ssyn"]["search"] if w["module"] == "leaf") == [1, 1], r
prove(result, reentry)

colors = root / "fold.prp"
colors.write_text("""mod top(a:U1,b:U1,c:U1,d:U1) -> (y:U1@[0]) {
  mut t:U1 = 0
  mut u:U1 = 0
  {::[color=1]
    t = ~(a & b)
  }
  {::[color=2]
    u = ~(t & c)
  }
  {::[color=3]
    y = u ^ d
  }
}
""")
limits = [*staged, "--set", "synth.flat_sweep=false", "--set", "synth.ssyn.slots=3", "--set", "synth.ssyn.windows=6", "--set", "synth.ssyn.calls=48"]
small, impl = synth("colors", colors, *limits, "--set", "lhd.jobs=1", mapped=False)
large, other = synth("colors_parallel", colors, *limits, "--set", "lhd.jobs=4", mapped=False)
assert impl.read_bytes() == other.read_bytes()
assert {c["color"] for c in small["sta"]["designs"][0]["colors"]} == {1, 2, 3}
assert small["abc"]["mapper"] == "ssyn" and "usyn" not in small
stats = small["ssyn"]
assert stats["after"] == large["ssyn"]["after"]
assert 3 <= stats["windows"] <= 6 and stats["calls"] <= 48
assert all(w["cells"] == 1 for w in stats["search"][:3])
assert stats["after"]["area"] * (1000 - stats["after"]["wns_ps"]) ** 2 <= stats["before"]["area"] * (1000 - stats["before"]["wns_ps"]) ** 2
prove(impl, colors)

# With a late input from another color, a failing region is mapped again. The
# round is reported and keeps the function.
sdc_text = sdc.read_text()
sdc.write_text(sdc_text.replace("-period 1.0", "-period 0.03"))
chain = root / "late.prp"
chain.write_text("""mod top(a:U8, b:U8, c:U1) -> (y:U1@[0]) {
  mut t:U9 = 0
  {::[color=1]
    t = a + b
  }
  {::[color=2]
    y = ((((t#[8] & a#[0]) ^ b#[1]) & a#[2]) ^ b#[3]) & c
  }
}
""")
late = {}
for rounds in (0, 1):
    late[rounds], impl = synth(f"late{rounds}", chain, "--set", "synth.flat_sweep=false", "--set", "synth.ssyn.calls=0", "--set", f"synth.ssyn.remap={rounds}", mapped=False)
    steps = [s for s in json.loads((root / f"late{rounds}.json").read_text())["recipe"] if s.startswith("synth.ssyn.remap round=")]
    assert len(steps) == rounds, steps
    prove(impl, chain)
sdc.write_text(sdc_text)

# The same two-output cone can cross its shared input when critical.
# Far from the worst slack, the shared driver becomes a separate root.
split = root / "split.v"
split.write_text("""module top(input a,b,c,d,e,f,output y,z,u,v);
wire x,l,r,p,q,s,t;
NAND2 start(.A(a),.B(b),.Y(t));
NAND2 stem(.A(t),.B(c),.Y(x));
NAND2 left(.A(x),.B(c),.Y(l));
NAND2 right(.A(x),.B(d),.Y(r));
NAND2 left_out(.A(l),.B(e),.Y(y));
NAND2 right_out(.A(r),.B(f),.Y(z));
NAND2 other(.A(c),.B(d),.Y(p));
NAND2 other_out(.A(p),.B(e),.Y(u));
I32 unary(.A(f),.Y(q));
I32 unary2(.A(q),.Y(s));
I32 unary3(.A(s),.Y(v));
endmodule
""")
cone_opts = ["--set", "synth.ssyn.cones=true", "--set", "synth.ssyn.search=depth", "--set", "synth.ssyn.slots=3",
             "--set", "synth.ssyn.conflicts=1000", "--set", "synth.ssyn.windows=4"]
prior = sdc.read_text()
for name, port in (("critical", "y"), ("relaxed", "u")):
    sdc.write_text(prior + f"set_output_delay -clock virtual 0.50 [get_ports {port}]\n")
    data, impl = synth(name, split, *cone_opts)
    wins = data["ssyn"]["search"]
    by_root = {w["root"]: w for w in wins}
    assert wins[0]["root"] == ("left_out" if name == "critical" else "other_out"), wins
    assert set(by_root["other_out"]["members"]) == {"other", "other_out"}
    assert set(by_root["right_out"]["members"]) == {"right", "right_out"}
    members = [m for w in wins for m in w["members"]]
    assert len(members) == len(set(members)) and not any(m.startswith("unary") for m in members)
    left = by_root["left_out"]
    if name == "critical":
        assert set(left["members"]) == {"stem", "left", "left_out"}
        assert left["sharing_limit"] == 4 and left["shared"] == 1 and left["outputs"] == 2
    else:
        assert set(left["members"]) == {"left", "left_out"} and left["sharing_limit"] == 2
        assert set(by_root["stem"]["members"]) == {"start", "stem"}
    prove(impl, split)
sdc.write_text(prior)
# Independent cones with the same inputs can occupy one two-output cell.
# Put the inverted output first to exercise both assignments of its lanes.
pair = root / "pair.v"
pair.write_text("""module top(input a,b,output y,z);
NAND2 first(.A(a),.B(b),.Y(y));
AND2 second(.A(a),.B(b),.Y(z));
endmodule
""")
data, impl = synth("pair", pair, *cone_opts)
assert data["ssyn"]["search"][0]["outputs"] == 2
assert data["ssyn"]["commits"] and data["sta"]["designs"][0]["cells"] == 1
prove(impl, pair)

broadcast = root / "broadcast.v"
broadcast.write_text("""module top(input a,b,c,d,e,f,g,output y,z,u,v,w);
wire x = a ^ b;
assign y = (x & c) ^ (d | f);
assign z = x | d;
assign u = x ^ e;
assign v = x & f;
assign w = x | g;
endmodule
""")
for option in ("auto", "false"):
    name = "virtual_" + option
    data, impl = synth(name, broadcast, *cone_opts, "--set", "synth.ssyn.virtual_buffers=true",
                       "--set", "synth.fanout.max=2", "--set", f"synth.place.virtual_buffers.realize={option}", mapped=False)
    stats = data["ssyn"]
    assert stats["windows"] and stats["before"]["virtual_buffers"] > 0 and stats["after"]["over"] == 0
    result = json.loads((root / f"{name}.json").read_text())
    phases = [p["name"] for p in result["phases"]]
    if option == "auto":
        assert phases.count("pass.tmap.realize") == 1 and phases.index("synth.ssyn") < phases.index("pass.tmap.realize")
        assert any(step.startswith("synth.fanout.realized ") and " over=0 " in step for step in result["recipe"])
    else:
        assert "pass.tmap.realize" not in phases
    prove(impl, broadcast)

# Each NAND drives one port. Both ports exceed the Liberty load limit.
# Parallel violations add one level to the longest path, not two.
loaded = root / "loaded.v"
loaded.write_text("""module top(input a,b,c,output y,z);
wire x;
NAND2 first(.A(a),.B(b),.Y(x));
NAND2 left(.A(x),.B(c),.Y(y));
NAND2 right(.A(x),.B(b),.Y(z));
endmodule
""")
sdc.write_text(sdc.read_text() + "set_load 0.032 [all_outputs]\n")
for mode in ("depth", "depth_drive"):
    data, impl = synth(mode, loaded, "--set", f"synth.ssyn.search={mode}", "--set", "synth.ssyn.windows=1", "--set", "synth.ssyn.slots=5")
    window = data["ssyn"]["search"][0]
    assert data["ssyn"]["before"]["violations"] >= 2
    assert (window["logic_depth"], window["depth"], window["repair_depth"]) == (2, 2, 3), window
    assert window["first_depth"] == (2 if mode == "depth" else 3), window
    assert window["first_depth"] + len(window["models_by_depth"]) - 1 == 3, window
    prove(impl, loaded)
