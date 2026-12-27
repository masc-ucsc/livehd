# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""An RTL edit maps its own color again, and the colors joined along the slow path only when their logic changed.
The run after goes straight to the mapping that the last one published."""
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
source = """module m(input clk, input [11:0] a, b, c, input [39:0] d, e, input [1:0] s, output reg [11:0] y, output reg [39:0] z, output reg p);
  reg [11:0] ra, rb, rc; reg [39:0] rd, re; reg [1:0] rs;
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


def synth(text, *options):
    """For each mapping the cache verdict on every region, the colors that each pass of the cell rounds opened, the netlist.

    The mappings: the colors one by one, the same against measured times, and the joined ones. The covers behind them do not
    count, because one that loses leaves no cache. Without the generator, a cover that wins keeps the colors."""
    global log
    rtl.write_text(text)
    shutil.rmtree(work / "logs", ignore_errors=True)
    log = run("synth", rtl, "--top", "m", "--workdir", work, "--stats", "--emit", f"verilog:{root}/net.v",
              "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--set", "synth.ware.direct=false", *options)
    mappings = [dict(re.findall(r"region='(\w+)' .*?cache=(\w+)", path.read_text())) for path in sorted((work / "logs").glob("*_bsyn.log"))]
    rounds = [int(n) for n in re.findall(r"cell rounds: \d+ rounds .* modules as in the last run, (\d+) of \d+ open", log)]
    assert len(mappings) >= (2 if goes_on() else 3) and (goes_on() or " joins colors " in log), log
    return mappings[:2 if goes_on() else 3], rounds, (root / "net.v").read_bytes()


def goes_on():
    """The mapping that the run started from, and how many regions had new logic since the search."""
    found = re.search(r"goes on from the last run: mapping (\S+), cover \S+, (\d+) regions edited", log)
    return found and (found[1], int(found[2]))


def published():
    """The last mapping that a full run kept: the second one works against measured times and the third one joins colors."""
    kept = re.findall(r"mapping (\d+): area \S+ clock \S+ kept", log)
    return {2: "reachable", 3: "joined"}[int(kept[-1])]


def carried():
    """The modules that took back their finished netlist, all modules, the cells that the others kept of theirs, all of their
    cells, and if the run ended there: without a search."""
    found = re.search(r"goes on from the last netlist: (\d+) of (\d+) modules as they were, (\d+) of (\d+) cells of the others, (\w+)", log)
    return found and (*map(int, found.groups()[:4]), found[5] == "kept")


def prove():
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells", "--top", "m",
        "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", root / "proof.json")
    lec = json.loads((root / "proof.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec


missed = lambda mapping: {region for region, cache in mapping.items() if cache != "hit"}
run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
shard, shards = int(os.environ.get("TEST_SHARD_INDEX", 0)), int(os.environ.get("TEST_TOTAL_SHARDS", 1))
if shards > 1:
    Path(os.environ["TEST_SHARD_STATUS_FILE"]).touch()

if shard == 0:
    first, _, net = synth(source)
    assert missed(first[0]) == set(first[0]), first

    # Without an edit nothing is mapped, and every color takes back its finished netlist. The constraints count by what they say,
    # wherever the file is.
    sdc = sdc.rename(root / "moved.sdc")
    same, rounds, again = synth(source)
    assert goes_on() == ("joined", 0) and carried()[0] == carried()[1] and carried()[-1], log
    assert not any(map(missed, same)) and not rounds and again == net, (same, rounds)

    # Beside the slow path: its own color, in each mapping.
    beside = source.replace("rd + re", "rd - re")
    mappings, rounds, _ = synth(beside)
    assert not goes_on(), "that color is more than a quarter of the design"
    own, group = missed(mappings[0]), set(mappings[2]) - missed(mappings[0])  # the group can have the name of a color in it
    assert len(own) == 1 and len(group) == 1 and all(missed(mapping) <= own for mapping in mappings), (own, group, mappings)
    assert rounds and max(rounds) == 1, rounds
    prove()

    # On the slow path: its own color and the group. The color of the earlier edit comes from the cache now.
    mappings, rounds, _ = synth(beside.replace("mix + rc", "mix + ~rc"))
    assert len(missed(mappings[0])) == 1 and not any(own & missed(mapping) for mapping in mappings), (own, mappings)
    assert group & missed(mappings[-1]), (group, mappings)
    assert rounds and all(rounds), rounds
    prove()

if shard == shards - 1:
    # In a design of many colors an edit is a small part, so the run also starts from the last mapping. Its result does not depend
    # on the number of threads.
    sums = "".join(f"  always @(posedge clk) q{i} <= rs[0] ? (rs[1] ? rd & re : rd | re) : rd + (re ^ 16'd{i * 2741});\n" for i in range(12))
    ports = "".join(f", output reg [11:0] q{i}" for i in range(12))
    many = source.replace("output reg p)", f"output reg p{ports})").replace("endmodule", sums + "endmodule")
    work = root / "many"
    first, _, net = synth(many)
    last = published()
    assert len(first[0]) > 10, first
    changed, options = many.replace("rd + (re ^ 16'd2741)", "rd - (re ^ 16'd2741)"), ("--set", "lhd.jobs=1")
    mappings, rounds, _ = synth(changed)
    assert goes_on() == (last, 1) and all(len(missed(mapping)) <= 1 for mapping in mappings), (log, mappings)
    # It starts from the finished netlist: all other modules as they were, and the edited one keeps the cells that the edit left alone.
    same, modules, kept, cells, _ = carried()
    assert modules - 2 <= same < modules and 0 < kept < cells, log
    prove()
    mappings, _, edited = synth(changed)
    assert goes_on() == (last, 1) and not any(map(missed, mappings)), (log, mappings)
    work = root / "serial"
    assert synth(many, *options)[2] == net
