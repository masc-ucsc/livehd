# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Colors are mapped as one region when that makes a better design: those along a slow path, and those with time to spare. The
netlist is proven and cached."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
rtl = root / "m.v"
# A sum, a comparison and another sum on one path: three colors. The logic beside it is far from critical.
rtl.write_text("""module m(input clk, input [11:0] a, b, c, input [15:0] d, e, input [1:0] s, output reg [11:0] y, output reg [15:0] z, output reg p);
  reg [11:0] ra, rb, rc; reg [15:0] rd, re; reg [1:0] rs;
  wire [11:0] sum = ra + rb;
  wire [11:0] mix = sum < rc ? sum ^ {rc[5:0], rb[11:6]} : (sum & rc) | ra;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c; rd <= d; re <= e; rs <= s;
    y <= mix + rc;
    p <= ^mix[5:0] & (sum > ra);
    z <= rs[0] ? (rs[1] ? rd & re : rd | re) : (rs[1] ? rd ^ re : ~rd);
  end
endmodule
""")


def run(*args):
    proc = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert proc.returncode == 0, (args, proc.stderr[-1500:], proc.stdout[-1000:])
    return proc.stdout


def synth(period_ns, *extra, work):
    """The groups of every mapping, the verdict on every mapping, the design's report, the netlist and the regions mapped."""
    sdc, out, net = root / "m.sdc", root / "m.json", root / "net.v"
    sdc.write_text(f"create_clock -name clk -period {period_ns} [get_ports clk]\n")
    log = run("synth", rtl, "--top", "m", "--workdir", root / work, "--stats", "--result-json", out, "--emit", f"verilog:{net}",
              "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", *(x for e in extra for x in ("--set", e)))
    groups = [(int(n), colors.split("+")) for n, colors in re.findall(r"mapping (\d+) joins colors (\S+) of m$", log, re.MULTILINE)]
    changes = re.findall(r"mapping (\d+): area x(\S+), clock x(\S+), (kept|refused)", log)
    verdicts = {int(n): kept == "kept" for n, *_, kept in changes}
    # With time to spare only area counts.
    assert period_ns < 1 or all((float(area) < 1) == (kept == "kept") for _, area, _, kept in changes), changes
    design, = json.loads(out.read_text())["qor"]["sta"]["designs"]
    misses = json.loads((root / work / "synth/qor.json").read_text())["incremental"]["misses"]
    return groups, verdicts, design, net.read_bytes(), misses


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
# Out of reach, and missed by a little: the search works towards another clock in one and not in the other. And met with time
# to spare.
for period in (0.01, 0.185, 10):
    groups, verdicts, joined, net, misses = synth(period, work=f"join-{period}")
    assert groups and all(len(colors) > 1 and len(set(colors)) == len(colors) for _, colors in groups), groups
    assert {n for n, _ in groups} == {max(verdicts)} and verdicts[max(verdicts)] and misses > 0, (groups, verdicts, misses)

    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{root}/join-{period}/synth/net", "--lib", f"lg:{root}/cells", "--top", "m",
        "--set", "formal.effort=proof", "--workdir", root / f"proof-{period}", "--result-json", root / "proof.json")
    lec = json.loads((root / "proof.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec

# The mapping that won finds its regions on the next run.
again = synth(period, work=f"join-{period}")
assert again[0] == groups and again[3:] == (net, 0), again[:2]
apart = synth(period, "synth.backsynth.join=0", work="apart")
# By itself every color is mapped for area at once, so there is no other mapping.
assert not apart[0] and not apart[1] and apart[2]["wns"] > 0 and apart[3] != net, apart[:2]

# Joining the asynchronous read with its arithmetic moves the SRAM into a
# different parent. Its generated Liberty name follows that parent. The
# trial must see the same read path as the baseline even if it loses on cost.
memory = root / "memory.v"
memory.write_text("""module m(input clk, input [5:0] ra, wa, input [15:0] wd, x, y, input we, output reg [15:0] q);
  reg [15:0] mem [0:63];
  reg [15:0] a, b;
  always @(posedge clk) begin
    if (we) mem[wa] <= wd;
    a <= x;
    b <= y;
  end
  wire [15:0] d = mem[ra];
  always @(posedge clk) q <= (d + a) ^ (b + (d << 1));
endmodule
""")
clock = root / "memory.sdc"
clock.write_text("create_clock -name clk -period 0.03 [get_ports clk]\n")
views = Path(lib).parent
work = root / "memory"
log = run("synth", memory, "--top", "m", "--workdir", work, "--stats", "--set", f"synth.liberty={lib}",
          "--set", f"synth.lef={views}/wireframe.tech.lef,{views}/wireframe.lef", "--set", f"synth.sdc={clock}",
          "--set", "synth.memory=sram", "--set", "synth.memory.max_bits=256", "--set", "synth.place=false", "--set", "synth.rcx_rules=")
assert len(list((work / "synth/sram").glob("*.lib"))) == 1, log
joined = re.search(r"mapping (\d+) joins colors \d+\+\S+ of m$", log, re.MULTILINE)
assert joined, log
trial = re.search(rf"mapping {joined[1]}: area x\S+, clock x\S+, (.*)", log)
assert trial and "timing coverage" not in trial[1], log
