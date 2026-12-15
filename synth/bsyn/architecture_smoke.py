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
# Alternate requests in one workdir. A cached direct seed still identifies
# automatic products, and a timing retry cannot displace a pinned choice.
forced = {}
for kind in ("tdm", "csa", "tree", "array"):
    net, trials, _ = synth("mult", product, "synth.multiplier=" + kind)
    assert not trials
    forced[kind] = net
assert len(set(forced.values())) == 4
for mode in ([], ["synth.backsynth.generator=timing"]):
    net, trials, _ = synth("mult", product, *mode)
    assert len(trials) == 1 and "tdm->csa" in trials[0], trials
    assert net == forced["csa" if " accepted " in trials[0] else "tdm"]
off, trials, _ = synth("mult", product, "synth.backsynth.generator=off")
assert not trials and off == forced["tdm"]
assert synth("mult", product, "synth.multiplier=csa")[0] == forced["csa"]

# Force an actual change of winner. Check that the published graph is the
# selected implementation, including on a warm retry, and prove it against RTL.
small = """module m(input clk, input [2:0] a,b, output reg y);
  wire [5:0] p=a*b;
  always @(posedge clk) y<=p[2];
endmodule
"""
tdm = synth("small_tdm", small, "synth.multiplier=tdm")[0]
csa = synth("small_csa", small, "synth.multiplier=csa")[0]
assert tdm != csa
for _ in range(2):
    net, trials, _ = synth("small", small)
    assert len(trials) == 1 and "tdm->csa accepted" in trials[0], trials
    assert net == csa
subprocess.run(["lhd/lhd", "pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib"], check=True)
subprocess.run(["lhd/lhd", "lec", "--ref", f"verilog:{root}/small.v", "--impl", f"lg:{root}/small/synth/net",
                "--lib", f"lg:{root}/cells", "--top", "m", "--set", "formal.effort=proof", "--workdir", root / "proof",
                "--result-json", root / "proof.json"], check=True)
lec = json.loads((root / "proof.json").read_text())["lec"]
assert lec["verdict"] == "proven-full" and not lec["bounded"], lec

add = """module m(input clk, input [19:0] a,b, output reg [19:0] y);
  always @(posedge clk) y<=a+b;
endmodule
"""
auto = synth("adder", add)[0]
assert auto == synth("adder", add, "synth.adder=brent")[0]
assert auto != synth("adder", add, "synth.adder=rca")[0]
assert "backward cover prefix" in synth("adder", add, "synth.adder=auto", covers=True)[2]
assert "backward cover prefix" not in synth("adder", add, "synth.adder=rca", covers=True)[2]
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
