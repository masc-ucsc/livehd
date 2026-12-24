# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""An RTL edit maps its own color again, and the colors joined along the slow path only when their logic changed."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
rtl, sdc, work = root / "m.v", root / "m.sdc", root / "work"
sdc.write_text("create_clock -name clk -period 0.01 [get_ports clk]\n")  # out of reach
# The colors of y and p meet on one slow path. The sum of z is a color beside it.
source = """module m(input clk, input [11:0] a, b, c, input [15:0] d, e, input [1:0] s, output reg [11:0] y, output reg [15:0] z, output reg p);
  reg [11:0] ra, rb, rc; reg [15:0] rd, re; reg [1:0] rs;
  wire [11:0] sum = ra + rb;
  wire [11:0] mix = sum < rc ? sum ^ {rc[5:0], rb[11:6]} : (sum & rc) | ra;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c; rd <= d; re <= e; rs <= s;
    y <= mix + rc;
    p <= ^mix[5:0] & (sum > ra);
    z <= rs[0] ? (rs[1] ? rd & re : rd | re) : rd + re;
  end
endmodule
"""


def run(*args):
    proc = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert proc.returncode == 0, (args, proc.stderr[-1500:], proc.stdout[-1000:])
    return proc.stdout


def synth(text):
    """For each mapping the cache verdict on every region, the colors that each pass of the cell rounds opened, the netlist.

    The mappings: the colors one by one, the same against measured times, and the joined ones. The covers behind them do not
    count, because one that loses leaves no cache. Without the generator, a cover that wins keeps the colors."""
    rtl.write_text(text)
    shutil.rmtree(work / "logs", ignore_errors=True)
    log = run("synth", rtl, "--top", "m", "--workdir", work, "--stats", "--emit", f"verilog:{root}/net.v",
              "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--set", "synth.ware.direct=false")
    mappings = [dict(re.findall(r"region='(\w+)' .*?cache=(\w+)", path.read_text())) for path in sorted((work / "logs").glob("*_bsyn.log"))]
    rounds = [int(n) for n in re.findall(r"cell rounds: \d+ rounds .* modules as in the last run, (\d+) of \d+ open", log)]
    assert len(mappings) >= 3 and " joins colors " in log, log
    return mappings[:3], rounds, (root / "net.v").read_bytes()


def prove():
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells", "--top", "m",
        "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", root / "proof.json")
    lec = json.loads((root / "proof.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec


missed = lambda mapping: {region for region, cache in mapping.items() if cache != "hit"}
run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
first, _, net = synth(source)
assert missed(first[0]) == set(first[0]), first

# Without an edit nothing is mapped, and no color goes through the cell rounds.
same, rounds, again = synth(source)
assert not any(map(missed, same)) and rounds and not any(rounds) and again == net, (same, rounds)

# Beside the slow path: its own color, in each mapping.
beside = source.replace("rd + re", "rd - re")
mappings, rounds, _ = synth(beside)
own, group = missed(mappings[0]), set(mappings[2]) - set(mappings[0])
assert len(own) == 1 and len(group) == 1 and all(missed(mapping) <= own for mapping in mappings), (own, group, mappings)
assert rounds and max(rounds) == 1, rounds
prove()

# On the slow path: its own color and the group. The color of the earlier edit comes from the cache now.
mappings, rounds, _ = synth(beside.replace("mix + rc", "mix + ~rc"))
assert len(missed(mappings[0])) == 1 and not any(own & missed(mapping) for mapping in mappings), (own, mappings)
assert group & missed(mappings[2]), (group, mappings)
assert rounds and all(rounds), rounds
prove()
