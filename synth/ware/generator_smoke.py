# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Exercise both adapters with unfamiliar pin names and both arithmetic phases."""

import os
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
    check(mapper, "add", "fallback", "pass.color.ware_arith=false", rtl=mixed)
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
