# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check direct XAG architecture selection and the common memory policy."""

import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("inou/lefdef/tests/data/sky130hd.lib")
sdc = root / "m.sdc"
sdc.write_text("""create_clock -name clk -period 0.1 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {a* b*}]
set_output_delay -clock clk 0 [all_outputs]
""")


def synth(key, source, *options, mapper="bsyn", covers=False):
    work = root / key
    rtl = root / (key + ".v")
    rtl.write_text(source)
    args = ["lhd/lhd", "synth", rtl, "--top", "m", "--stats", "--workdir", work, "--result-json", root / "r.json",
            "--emit", f"verilog:{root}/mapped.v", "--set", f"synth.mapper={mapper}", "--set", f"synth.liberty={lib}",
            "--set", f"synth.sdc={sdc}", "--set", "synth.covers=" + ("auto" if covers else "false")]
    if mapper == "bsyn":
        args += ["--set", "synth.backsynth.rounds=0"]
    for option in options:
        args += ["--set", option]
    result = subprocess.run(args, capture_output=True, text=True)
    report = json.loads((root / "r.json").read_text())
    assert result.returncode == 0, (report.get("error"), result.stderr[-1000:])
    if mapper == "bsyn":
        assert not (work / "synth/qor.json.usyn.json").exists()
    trials = [s for s in report["recipe"] if s.startswith("synth.backsynth.generator ")]
    return (root / "mapped.v").read_bytes(), trials, result.stdout


product = """module m(input clk, input [5:0] a,b, output reg y);
  wire [11:0] p=a*b;
  always @(posedge clk) y<=p[5];
endmodule
"""
# Alternate requests in one workdir. An automatic product of a direct seed is a
# Dadda reduction, with no retry to time, and a pinned choice stays.
forced = {}
for kind in ("tdm", "csa", "tree", "array", "dadda"):
    net, trials, _ = synth("mult", product, "synth.multiplier=" + kind)
    assert not trials
    forced[kind] = net
assert len(set(forced.values())) == len(forced)
net, trials, _ = synth("mult", product)
assert not trials and net == forced["dadda"], trials
assert "backward cover prefix" in synth("auto_mult", product, covers=True)[2]
assert "backward cover dadda" not in synth("auto_mult", product, covers=True)[2]
assert synth("mult", product, "synth.multiplier=csa")[0] == forced["csa"]

small = """module m(input clk, input [2:0] a,b, output reg y);
  wire [5:0] p=a*b;
  always @(posedge clk) y<=p[2];
endmodule
"""
for _ in range(2):  # the warm run publishes the same graph
    assert synth("small", small)[0] == synth("small_dadda", small, "synth.multiplier=dadda")[0]
subprocess.run(["lhd/lhd", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib"], check=True)


def prove(name):
    subprocess.run(["lhd/lhd", "lec", "--ref", f"verilog:{root}/{name}.v", "--impl", f"lg:{root}/{name}/synth/net",
                    "--lib", f"lg:{root}/cells", "--top", "m", "--set", "formal.effort=proof", "--workdir", root / (name + "_proof"),
                    "--result-json", root / "proof.json"], check=True)
    lec = json.loads((root / "proof.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec


prove("small")
# Multiple products in one color, a widened sum, and a second use that
# requires a complete product. Preserve every carry in the published graph.
# All read p, so they are one color and the covers are whole-design trials.
dot = """module m(input clk, input [2:0] a,b, input [1:0] a2,b2, output reg [6:0] y, output reg [5:0] z,w);
  wire [5:0] p=a*b;
  always @(posedge clk) begin
    y<=p+a2*b2;
    z<=a2*b2;
    w<=p;
  end
endmodule
"""
synth("dot", dot, "synth.multiplier=dadda")
prove("dot")
assert "backward cover prefix" in synth("auto_dot", dot, covers=True)[2]
assert "backward cover prefix" not in synth("pin_dot", dot, "synth.adder=brent", covers=True)[2]
# A sum in front of a product also gets the carry network with the fewest levels at a lower fanout.
preadd = """module m(input clk, input [2:0] a,b,a2, output reg [6:0] y);
  wire [3:0] s=a+a2;
  always @(posedge clk) y<=s*b;
endmodule
"""
assert "backward cover sklansky" in synth("auto_preadd", preadd, covers=True)[2]
for mapper in ("abc", "usyn"):
    synth(mapper + "_dot", dot, "synth.multiplier=dadda", mapper=mapper)
    prove(mapper + "_dot")

# Not wide enough for a color of its own: the covers of a one-color design are whole-design trials.
add = """module m(input clk, input [10:0] a,b, output reg [10:0] y);
  always @(posedge clk) y<=a+b;
endmodule
"""
auto = synth("adder", add)[0]
assert auto == synth("adder", add, "synth.adder=brent")[0]
assert auto != synth("adder", add, "synth.adder=rca")[0]
assert "backward cover prefix" in synth("adder", add, "synth.adder=auto", covers=True)[2]
assert "backward cover prefix" not in synth("adder", add, "synth.adder=rca", covers=True)[2]
# With a delay target the automatic generator runs before cleanup. Whole-design
# carry trials must still be available on a miss and respect explicit pinning.
trials = synth("budget", add, "synth.delay=100", covers=True)[2]
pinned = synth("budget", add, "synth.delay=100", "synth.adder=rca", covers=True)[2]
for kind in ("brent", "sklansky", "prefix"):
    assert "backward cover " + kind in trials, trials
    assert "backward cover " + kind not in pinned, pinned

shift = """module m(input clk, input [15:0] a, input [3:0] b, output reg [15:0] y);
  always @(posedge clk) y<=a<<b;
endmodule
"""
assert "backward cover reverse" in synth("shift", shift, covers=True)[2]
assert "backward cover reverse" not in synth("shift", shift, "synth.barrel=log", covers=True)[2]

memory = """module m(input clk, input [5:0] a,b, input [7:0] d, input we, output [7:0] q);
  reg [7:0] rf [0:63];
  always @(posedge clk) if (we) rf[a]<=d;
  assign q=rf[b];
endmodule
"""
for mapper in ("abc", "usyn", "bsyn"):
    def storage(mode, bits=257):
        return synth(mapper + mode, memory, "synth.memory=" + mode, f"synth.memory.max_bits={bits}", mapper=mapper)[0]

    assert storage("auto") == storage("macro")
    assert b"_blasted" in storage("auto", 1024)
    assert b"_blasted" in storage("flops")
    assert b"cgen_memory" in storage("sram")
    assert (root / (mapper + "sram") / "synth/sram.lef").exists()
