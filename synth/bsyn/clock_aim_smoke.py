# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A clock out of reach: the design works towards one it can reach. A clock within reach changes nothing."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
rtl = root / "m.v"
# One slow path through two sums, beside logic that is far from critical but can also be made faster for more area.
rtl.write_text("""module m(input clk, input [15:0] a, b, c, input [31:0] d, e, input [3:0] s, output reg [15:0] y, output reg [31:0] z,
                output reg p, output reg [3:0] q);
  reg [15:0] ra, rb, rc; reg [31:0] rd, re; reg [3:0] rs;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c; rd <= d; re <= e; rs <= s;
    y <= (ra + rb) ^ (rc + {rb[7:0], ra[15:8]} + ra);
    z <= rs[0] ? (rs[1] ? rd & re : rd | re) : (rs[2] ? rd ^ re : rs[3] ? ~rd : re);
    p <= rd < re;
    q <= rd[3:0] + re[3:0];
  end
endmodule
""")


def run(*args):
    proc = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert proc.returncode == 0, (args, proc.stderr[-1500:], proc.stdout[-1000:])
    return proc.stdout


def synth(period_ns, aim):
    """What the log says about the aims, the report of the design, the netlist, and the regions mapped."""
    sdc, out, work = root / "m.sdc", root / "m.json", root / f"{aim}-{period_ns}"
    sdc.write_text(f"create_clock -name clk -period {period_ns} [get_ports clk]\n")
    log = run("synth", rtl, "--top", "m", "--workdir", work, "--stats", "--result-json", out, "--emit", f"verilog:{root}/net.v",
              "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--set", f"synth.backsynth.aim={aim}",
              "--set", "synth.backsynth.join=0")  # every color by itself, so only the aim differs
    aims = [(stage, float(reached), float(towards)) for stage, reached, towards
            in re.findall(r"aim after (.*): clk reaches (\S+) ps, works towards (\S+) ps", log)]
    design, = json.loads(out.read_text())["qor"]["sta"]["designs"]
    misses = json.loads((work / "synth/qor.json").read_text())["incremental"]["misses"]
    return aims, design, (root / "net.v").read_bytes(), misses


aims, aimed, net, _ = synth(0.001, "reachable")
assert aims[0][0] == "the first mapping" and aims[0][2] < 0.85 * aims[0][1], aims
assert all(0.8 < towards / reached < 0.95 for _, reached, towards in aims[1:]), aims
none, asked, _, _ = synth(0.001, "requested")
assert not none, none
# In ns, like the slacks. Without latches the shortest clock is the requested one plus what it misses.
delay = lambda d: d["setup_summary"]["shortest_periods_ps"]["clk"] / 1000
for design in (aimed, asked):
    assert abs(delay(design) - (0.001 - design["wns"])) < 1e-5, design
print("aimed", aimed["area"], delay(aimed), "requested", asked["area"], delay(asked), aims)
assert aimed["area"] < 0.95 * asked["area"] and delay(aimed) < 1.1 * delay(asked), (aimed, asked)

run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{root}/reachable-0.001/synth/net", "--lib", f"lg:{root}/cells", "--top", "m",
    "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", root / "proof.json")
lec = json.loads((root / "proof.json").read_text())["lec"]
assert lec["verdict"] == "proven-full" and not lec["bounded"], lec
# Both mappings of the design find their regions on the next run.
assert synth(0.001, "reachable")[2:] == (net, 0)

met = [synth(10, aim) for aim in ("reachable", "requested")]
assert not met[0][0] and met[0][1]["wns"] > 0 and "shortest_periods_ps" not in met[0][1]["setup_summary"], met[0][:2]
assert met[0][2] == met[1][2]
