# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Exercise both adapters with unfamiliar pin names and both arithmetic phases."""

import json
import subprocess
import os
import re
from pathlib import Path

from compare import measure, prove, run, source


def pair(name, pins, functions, forbidden=False):
    cell = f"cell({name}) {{ area: 1;\n"
    if forbidden:
        cell += "dont_use: true;\n"
    for pin in pins:
        cell += f"pin({pin}) {{ direction: input; capacitance: 0.002; }}\n"
    for out, function in functions:
        cell += f'pin({out}) {{ direction: output; function: "{function}";\n'
        for pin in pins:
            cell += f'timing() {{ related_pin: "{pin}"; timing_sense: non_unate;\n'
            for table in ["cell_rise", "cell_fall", "rise_transition", "fall_transition"]:
                cell += f'{table}(ware_test) {{ values("0.1, 0.2", "0.2, 0.3"); }}\n'
            cell += "}\n"
        cell += "}\n"
    return cell + "}\n"


root = Path(os.environ["TEST_TMPDIR"])
base = Path("inou/lefdef/tests/data/sky130hd.lib")
lib = root / "test.lib"
text = base.read_text().rstrip()[:-1] + """
lu_table_template(ware_test) {
  variable_1: input_net_transition;
  variable_2: total_output_net_capacitance;
  index_1("0.01, 0.1");
  index_2("0.001, 0.1");
}
"""
half = [("hi", "x & y"), ("lo", "x ^ y")]
full = [("par", "!(x ^ y ^ z)"), ("next", "!((x&y)|(y&z)|(x&z))")]
text += pair("forbidden", "xy", half, True)
text += pair("two", "xy", half)
text += pair("three", "zxy", full)
no_lookahead = root / "pairs_only.lib"
no_lookahead.write_text(text + "}\n")
text += pair("either", "pqr", [("w", "!(p | (q & r))")])
text += pair("both", "pqr", [("w", "!(p & (q | r))")])
lib.write_text(text + "}\n")


def check(mapper, kind, expected, *extra, library=lib, rtl=None):
    result = measure("lhd/lhd", root, library, mapper, kind, 4, True, verify=True, extra=extra, text=rtl)
    assert result[0] == expected, result[:5]
    net = (root / f"{mapper}_{kind}4_1.mapped.v").read_text()
    assert "forbidden" not in net
    if expected.startswith("paired"):
        assert "two " in net and "three " in net, net[:400]
    return net


for mapper in ("usyn", "bsyn"):
    check(mapper, "add", "paired-add")
    check(mapper, "mul", "paired-product")
    check(mapper, "rf", "register-file-binary")
    check(mapper, "add", "fallback", "synth.adder=rca")
    check(mapper, "mul", "fallback", "synth.multiplier=tree")
    check(mapper, "add", "fallback", library=base)
    check(mapper, "add", "paired-add")
    mixed = source("add", 4).replace("a+b", "(a+b)^5'h1b")
    net = check(mapper, "add", "paired-add", rtl=mixed)
    assert "module __ware_sum_" in net
    check(mapper, "add", "paired-add-carry1", "pass.usyn.ware_plan=*=logic,_g_add_0=carry1", rtl=mixed)
    check(mapper, "add", "fallback", "synth.ware.direct=false", rtl=mixed)
check("bsyn", "add", "fallback", rtl=source("add", 4).replace("a+b", "a-b"))

# The frontend keeps these two output registers outside the asynchronous
# memory. Require the direct bank and prove the extra cycle of latency.
sync = source("rf", 4).replace("output [3:0] y,z", "output reg [3:0] y,z")
sync = sync.replace("assign y=data[b];", "always @(posedge clk) y<=data[b];")
sync = sync.replace("assign z=data[c];", "always @(posedge clk) z<=data[c];")
check("bsyn", "rf", "register-file-binary", rtl=sync)

# Two independent half-word write ports cannot share a whole-word enable.
masked = source("rf", 4).replace("if(we) data[a]<=d;",
                                 "begin if(we) data[a][1:0]<=d[1:0]; if(d[0]) data[a][3:2]<=d[3:2]; end")
check("bsyn", "rf", "fallback", rtl=masked)

# A source attribute decides for its own block and wins over synth.ware.direct.
for mapper in ("usyn", "bsyn"):
    for pin, option, expected in (("false", "synth.ware.direct=smallest", "fallback"),
                                  ("fastest", "synth.ware.direct=false", "register-file-binary")):
        pinned = source("rf", 4).replace("  reg [3:0] data", f'  (* \\synth.ware.direct = "{pin}" *) reg [3:0] data')
        check(mapper, "rf", expected, option, rtl=pinned)
    check(mapper, "add", "paired-add-carry1", "synth.ware.direct=fastest")
refused = subprocess.run(["lhd/lhd", "synth", root / "usyn_add4_1.v", "--top", "m", "--set", "synth.ware.direct=true"],
                         capture_output=True, text=True)
assert refused.returncode and "smallest" in refused.stdout + refused.stderr, refused.stdout[-600:]

# Force a setup miss. The physical candidate must be offered to the same
# cover timer as ordinary recipes. Verify the graph that actually won.

auto = root / "auto"
auto.mkdir()
rtl = auto / "m.v"
rtl.write_text(source("add", 4))
sdc = auto / "m.sdc"
sdc.write_text("""create_clock -name clk -period 0.1 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {a* b*}]
set_output_delay -clock clk 0 [all_outputs]
""")
log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", auto / "work", "--set", f"synth.liberty={lib}",
           "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn", "--set", "synth.ware.direct=auto",
           "--stats", "-d", "ware-direct"])
assert "paired-add" in log, log[-800:]
prove("lhd/lhd", root, lib, rtl, auto / "work")

# Every recipe of the family computes the same function, and a plan reaches one operation by its instance name.
for kind, family in (("add", "paired-add"), ("mul", "paired-product")):
    for group in (1, 2, 3):
        net = check("bsyn", kind, f"{family}-carry{group}", f"pass.usyn.ware_plan=*=carry{group}")
        assert "_g_cla_" in net
        if kind == "mul":
            # Product bit zero comes straight from the partial product, before the carry chain.
            assert not re.search(r"_g_cla_r\d+_c0_", net)
    check("bsyn", kind, "fallback", "pass.usyn.ware_plan=*=logic")
check("bsyn", "rf", "fallback", "pass.usyn.ware_plan=memory=logic")
check("bsyn", "add", "paired-add", "pass.usyn.ware_plan=*=carry1", library=no_lookahead)

# The budget fits one generated cover. A memory-only design must spend it on the bank.
bank = root / "bank"
bank.mkdir()
rtl = bank / "m.v"
rtl.write_text(source("rf", 4))
sdc = bank / "m.sdc"
sdc.write_text("""create_clock -name clk -period 50 [get_ports clk]
set_input_delay -clock clk 0 [all_inputs]
set_output_delay -clock clk 0 [all_outputs]
""")
log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", bank / "work", "--set", f"synth.liberty={lib}",
           "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn", "--set", "synth.memory=flops",
           "--set", "synth.ware.direct=auto", "--set", "synth.backsynth.calls=9", "--stats", "-d", "ware-direct",
           "--result-json", bank / "report.json"])
assert "register-file-binary" in log and "covers: 2 mapped and sized" in log, log[-1000:]
prove("lhd/lhd", root, lib, rtl, bank / "work")

# One failing chain next to relaxed blocks. Each block gets its own recipe, the slow period is met with less area than
# the mapper alone, and what the search kept is the same design.
mix = root / "mix"
mix.mkdir()
rtl = mix / "m.v"
rtl.write_text("""module m(input clk, input we, input [1:0] wa, ra, input [3:0] a, b, c, d,
         output reg [8:0] crit, output reg [4:0] s0, output reg [3:0] q);
  reg [3:0] ar, br, cr, dr, rf [0:3]; reg wer; reg [1:0] war, rar;
  wire [7:0] product = ar * br;
  wire [4:0] sum = cr + dr;
  always @(posedge clk) begin
    ar <= a; br <= b; cr <= c; dr <= d; wer <= we; war <= wa; rar <= ra;
    if (wer) rf[war] <= dr;
    q <= rf[rar]; crit <= product + {cr, dr}; s0 <= sum;
  end
endmodule
""")


def search(direct, period):
    work = mix / f"{direct}_{period}"
    sdc = mix / f"{period}.sdc"
    sdc.write_text(f"create_clock -name clk -period {period} [get_ports clk]\n")
    report = mix / f"{direct}_{period}.json"
    log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--set", f"synth.liberty={lib}",
               "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn", "--set", "synth.memory=flops",
               "--set", f"synth.ware.direct={direct}", "--stats", "--result-json", report,
               "--emit", f"verilog:{mix}/{direct}_{period}.v"])
    design = json.loads(report.read_text())["qor"]["sta"]["designs"][0]
    return design, log, (mix / f"{direct}_{period}.v").read_text(), work


generic, *_ = search("false", 50)
small, log, net, work = search("auto", 50)
assert small["wns"] >= 0 and small["area"] < generic["area"], (small["area"], generic["area"], log[-800:])
covers = [line for line in log.splitlines() if "cover" in line]
assert any(re.search(r"covers: .* ware\d* kept", line) for line in covers), covers
assert "_g_csa_" in net and "_g_cpa_" in net
prove("lhd/lhd", root, lib, rtl, work)
tight, log, _, work = search("auto", 0.5)
assert "backward cover ware2 " in log, log[-800:]
prove("lhd/lhd", root, lib, rtl, work)
