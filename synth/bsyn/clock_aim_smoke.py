# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A clock out of reach: the design works towards one it can reach, also when its fanout trees get there early. A clock
within reach changes nothing."""
import json
import math
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
rtl = root / "m.v"
# One slow path through three sums, beside more logic that is far from critical but can also be made faster for more area.
rtl.write_text("""module m(input clk, input [15:0] a, b, c, input [63:0] d, e, input [3:0] s, output reg [15:0] y, output reg [63:0] z,
                output reg p, output reg [3:0] q);
  reg [15:0] ra, rb, rc; reg [63:0] rd, re; reg [3:0] rs;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c; rd <= d; re <= e; rs <= s;
    y <= ((ra + rb) ^ (rc + {rb[7:0], ra[15:8]} + ra)) + rc;
    z <= rs[0] ? (rs[1] ? rd & re : rd | re) : (rs[2] ? rd ^ re : rs[3] ? rd + re : re);
    p <= rd < re;
    q <= rd[3:0] + re[3:0];
  end
endmodule
""")


def run(*args):
    proc = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert proc.returncode == 0, (args, proc.stderr[-1500:], proc.stdout[-1000:])
    return proc.stdout


def synth(period_ns, aim, source=rtl, load=None, *settings):
    """What the log says about the aims, the report of the design, the netlist, the regions mapped, and what the log says about
    the fanout trees built for the next paths."""
    sdc, out, work = root / "m.sdc", root / "m.json", root / f"{source.stem}-{aim}-{period_ns}{'-set' if settings else ''}"
    sdc.write_text(f"create_clock -name clk -period {period_ns} [get_ports clk]\n"
                   + (f"set_load {load} [all_outputs]\n" if load else ""))
    # This fixture measures moving the aim as successive real fanout trees
    # shield the ports. Request those trees before the final cell rounds.
    log = run("synth", source, "--top", "m", "--workdir", work, "--stats", "--result-json", out, "--emit", f"verilog:{root}/net.v",
              "--set", "synth.place.virtual_data_buffers.realize=true",
              "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--set", f"synth.backsynth.aim={aim}",
              "--set", "synth.backsynth.join=0", *settings)  # every color by itself, so only the aim differs
    aims = [(stage, float(reached), float(towards)) for stage, reached, towards
            in re.findall(r"aim after (.*): clk reaches (\S+) ps, works towards (\S+) ps", log)]
    design, = json.loads(out.read_text())["qor"]["sta"]["designs"]
    misses = json.loads((work / "synth/qor.json").read_text())["incremental"]["misses"]
    trees = [(float(area), float(clock), verdict) for area, clock, verdict
             in re.findall(r"trees for the next paths: area x(\S+), clock x(\S+), (\w+)", log)]
    return aims, design, (root / "net.v").read_bytes(), misses, trees


def prove(source, work):
    run("lec", "--ref", f"verilog:{source}", "--impl", f"lg:{root}/{work}/synth/net", "--lib", f"lg:{root}/cells", "--top", "m",
        "--set", "formal.effort=proof", "--workdir", root / f"proof-{work}", "--result-json", root / "proof.json")
    lec = json.loads((root / "proof.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec


aims, aimed, net, _, trees = synth(0.001, "reachable")
assert aims[0][0] == "the first mapping" and aims[0][2] < 0.85 * aims[0][1], aims
assert all(0.8 < towards / reached < 0.95 for _, reached, towards in aims[1:]), aims
none, asked, _, _, never = synth(0.001, "requested")
assert not none and not never, (none, never)
# In ns, like the slacks. Without latches the shortest clock is the requested one plus what it misses.
delay = lambda d: d["setup_summary"]["shortest_periods_ps"]["clk"] / 1000
for design in (aimed, asked):
    assert abs(delay(design) - (0.001 - design["wns"])) < 1e-5, design
print("aimed", aimed["area"], delay(aimed), "requested", asked["area"], delay(asked), aims)
assert aimed["area"] < 0.95 * asked["area"] and delay(aimed) < 1.1 * delay(asked), (aimed, asked)

run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
prove(rtl, "m-reachable-0.001")
# Both mappings of the design find their regions on the next run.
assert synth(0.001, "reachable")[2:4] == (net, 0)

# `vs` drives a port and enables the data, which drives ports too. Without buffers at the ports from the start, the last step
# adds them: the one that takes the port off `vs` gains more than one step of the aim, so the first trees meet it while the
# data registers still drive their loads. Those come next.
ports = root / "ports.v"
ports.write_text("""module m(input clk, input v, input [7:0] d, output reg vq, output reg [7:0] q);
  reg [7:0] s; reg vs;
  always @(posedge clk) begin
    vs <= v; vq <= vs;
    if (v) s <= d;
    if (vs) q <= s;
  end
endmodule
""")
aims, design, _, _, trees = synth(0.001, "reachable", ports, 0.1, "--set", "synth.fanout.output_buffers=false")
first = next(reached for stage, reached, _ in aims if stage == "the fanout trees")
kept = [clock for _, clock, verdict in trees if verdict == "kept"]
print("ports", first, trees, design["area"], delay(design))
assert kept and all(area * clock**2 < 1 for area, clock, verdict in trees if verdict == "kept"), trees
assert trees[-1][2] == "refused" and trees[-1][0] * trees[-1][1] ** 2 >= 1, trees
assert 1000 * delay(design) < 1.01 * first * math.prod(kept) < 0.9 * first, (first, trees, design)
prove(ports, "ports-reachable-0.001-set")
# With them the design ends as fast and no larger, and the first mapping comes closer to what it can reach.
early, buffered, *_ = synth(0.001, "reachable", ports, 0.1)
assert delay(buffered) < 1.01 * delay(design) and buffered["area"] < 1.01 * design["area"], (buffered, design)
assert early[0][1] < aims[0][1], (early, aims)

met = [synth(10, aim) for aim in ("reachable", "requested")]
assert not met[0][4], met[0][4]
assert not met[0][0] and met[0][1]["wns"] > 0 and "shortest_periods_ps" not in met[0][1]["setup_summary"], met[0][:2]
assert met[0][2] == met[1][2]
