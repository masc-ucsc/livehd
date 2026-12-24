# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check adder shapes, prefix schedules and local deadlines independently."""

import re

from compare import measure, source
from generator_fixture import base, check, full, half, lib, pair, root, single, tables

# A relaxed and a tight per-operation deadline choose different points
# from the same library, with unchanged RTL and run-wide clock.
check("bsyn", "add", "paired-add", "pass.bsyn.ware_plan=*=auto@20000")
check("bsyn", "add", "parallel-add-kogge_stone", "pass.bsyn.ware_plan=*=auto@20")

for expr in ("a-b", "a+b+a_cin"):
    rtl = source("add", 4).replace("a+b", expr)
    if "a_cin" in expr:
        rtl = rtl.replace("input clk,", "input clk, input a_cin,")
    check("bsyn", "add", "paired-add", rtl=rtl)
for sign in ("", "signed "):
    unequal = f"module m(input clk, input {sign}[8:0] a, input {sign}[4:0] b, output [9:0] y); assign y=a-b; endmodule"
    check("bsyn", "add", "paired-add-brent", "pass.bsyn.ware_plan=*=brent", rtl=unequal)

check("bsyn", "add", "gate-add", library=single)
check("bsyn", "rf", "register-file-onehot1", library=single)

# A legal half adder and a NOR suffice even when every full adder is forbidden.
ha_only = root / "ha_only.lib"
ha_only.write_text(base.read_text().rstrip()[:-1] + tables
                   + pair("two", "yx", half) + pair("forbidden", "xyz", full, True) + "}\n")
for kind in ("add", "mul"):
    result = measure("lhd/lhd", root, ha_only, "bsyn", kind, 4, True, verify=True)
    net = (root / f"bsyn_{kind}4_1.mapped.v").read_text()
    assert result[0].startswith("paired-") and "two " in net and "forbidden" not in net, result[:5]

# Meeting a loose clock in the initial mapping should still allow a generated adder to compete.
result = measure("lhd/lhd", root, lib, "bsyn", "add", 8, True, verify=True,
                 extra=["synth.ware.direct=auto", "synth.covers=auto"], period=50)
assert "paired-add" in result[0], result[:5]

# Inverting paired cells can pass the carry directly from one stage to the next.
# Exercise both parities of the exported carry and the sum-only prefix tail.
negative = root / "negative.lib"
negative.write_text(lib.read_text().replace('function: "x & y"', 'function: "!(x & y)"')
                    .replace('function: "x ^ y"', 'function: "!(x ^ y)"'))
for width, recipe, truncate in ((5, "ripple", False), (6, "ripple", False), (8, "brent", True), (8, "brent", False)):
    rtl = source("add", width)
    if truncate:
        rtl = rtl.replace(f"[{width}:0]", f"[{width-1}:0]")
    result = measure("lhd/lhd", root, negative, "bsyn", "add", width, True, verify=True, text=rtl,
                     extra=[f"pass.bsyn.ware_plan=*={recipe}"])
    assert result[0].startswith("paired-add"), result[:5]

# Increment and decrement have only one nonzero addend bit. In a prefix
# schedule the high columns propagate carry or borrow without generating it.
for recipe, op, high in (("ripple", "+", 8), ("brent", "+", 8), ("carry2", "-", 7), ("brent", "-", 7)):
    rtl = f"module m(input clk, input [7:0] a, input b, output [{high}:0] y); assign y=a{op}b; endmodule"
    result = measure("lhd/lhd", root, lib, "bsyn", "add", 8, True, verify=True, text=rtl,
                     extra=[f"pass.bsyn.ware_plan=*={recipe}"])
    net = (root / "bsyn_add8_1.mapped.v").read_text()
    assert "two " in net and "three " not in net, result[:5]


def check_sum(inputs, expr, width, recipe="ripple", library=lib):
    rtl = f"module m(input clk, {inputs}, output [{width-1}:0] y); assign y={expr}; endmodule"
    result = measure("lhd/lhd", root, library, "bsyn", "add", width, True, verify=True, text=rtl, ports="a*",
                     extra=[f"pass.bsyn.ware_plan=*={recipe}"])
    # A single Sum must reach the generator, including when the RTL has several operators.
    assert result[0].startswith(("paired-add", "gate-add")) and "+" not in result[0], result[:5]
    return (root / f"bsyn_add{width}_1.mapped.v").read_text()


# The bottom five bits pass through and bit five only needs an inverter.
net = check_sum("input [7:0] a", "a+32", 9)
assert net.count("two _g_cpa_") == 2 and "three " not in net
for expr, recipe in (("a-1", "brent"), ("125-a", "carry2"), ("a+173", "kogge_stone"), ("a+32", "cska"), ("a+32", "csla")):
    net = check_sum("input [7:0] a", expr, 10, recipe)
    assert "three " not in net
check_sum("input [71:0] a", "a+72'hf00000000000000040", 73, "brent", single)

# Two extracted sums with the same port shapes need distinct constant specializations.
rtl = "module m(input clk, input [7:0] a,b, output [8:0] y,z); assign y=a+17; assign z=b+33; endmodule"
result = measure("lhd/lhd", root, lib, "bsyn", "add", 8, True, verify=True, text=rtl)
assert result[0].count("paired-add") == 2, result[:5]
assert (root / "bsyn_add8_1.mapped.v").read_text().count("module __ware_sum_") == 2

# Groups of full adders behind a small lookahead. The lowest group has the columns that are left. The carry comes in either
# phase, the top sum has no carry to compute, and a difference starts with a carry of one.
for width, group, expr, library in ((11, 3, "a+a1", lib), (12, 4, "a-a1", lib), (13, 5, "a+a1", negative), (10, 2, "a-a1", negative)):
    for out in (width, width + 1):
        net = check_sum(f"input [{width-1}:0] a,a1", expr, out, f"carry{group}", library)
        lowest = (width - 1) % group + 1
        assert min(map(int, re.findall(r"_g_cla_r\d+_c(\d+)_", net))) < lowest and "three _g_cpa_" in net, net[-600:]
# Where a full adder costs more than two gates, neither the lowest bit of a difference nor the top one of a sum has one.
net = check_sum("input [7:0] a,a1", "a-a1", 8, library="tech/lhdfake2n/base/cells.lib")
assert "1'b1" not in net and net.count("FA _g_cpa_") <= 7, net

# Only the overlapping columns need full adders. A third live row needs one
# carry-save stage, and four unequal rows exercise multiple reduction levels.
net = check_sum("input [15:0] a, input [4:0] a1", "a+a1", 17)
assert net.count("three _g_cpa_") == 4 and net.count("two _g_cpa_") == 12
net = check_sum("input [7:0] a,a1,a2", "a+a1+a2", 10, "brent")
assert net.count("three _g_csa_") == 8
net = check_sum("input signed [7:0] a, input signed [5:0] a1,a2, input signed [3:0] a3",
                "a-a1+a2-a3+13", 11, "carry2", single)
assert "_g_csa_" in net
# The low triple is already complete. There is no carry into the last XOR.
check_sum("input [1:0] a,a1,a2", "a+a1+a2", 2, "brent", negative)
