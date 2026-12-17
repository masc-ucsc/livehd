# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check adder shapes, prefix schedules and local deadlines independently."""

from compare import measure, source
from generator_fixture import base, check, full, half, lib, pair, root, single, tables

# A relaxed and a tight per-operation deadline choose different points
# from the same library, with unchanged RTL and run-wide clock.
check("bsyn", "add", "paired-add", "pass.usyn.ware_plan=*=auto@20000")
check("bsyn", "add", "parallel-add-kogge_stone", "pass.usyn.ware_plan=*=auto@20")

for expr in ("a-b", "a+b+a_cin"):
    rtl = source("add", 4).replace("a+b", expr)
    if "a_cin" in expr:
        rtl = rtl.replace("input clk,", "input clk, input a_cin,")
    check("bsyn", "add", "paired-add", rtl=rtl)
for sign in ("", "signed "):
    unequal = f"module m(input clk, input {sign}[8:0] a, input {sign}[4:0] b, output [9:0] y); assign y=a-b; endmodule"
    check("bsyn", "add", "paired-add-brent", "pass.usyn.ware_plan=*=brent", rtl=unequal)

check("bsyn", "add", "gate-add", library=single)
check("bsyn", "rf", "register-file-onehot1", library=single)

# A legal half adder and a NOR suffice even when every full adder is forbidden.
ha_only = root / "ha_only.lib"
ha_only.write_text(base.read_text().rstrip()[:-1] + tables
                   + pair("two", "yx", half) + pair("forbidden", "xyz", full, True) + "}\n")
for kind in ("add", "mul"):
    result = measure("lhd/lhd", root, ha_only, "usyn", kind, 4, True, verify=True)
    net = (root / f"usyn_{kind}4_1.mapped.v").read_text()
    assert result[0].startswith("paired-") and "two " in net and "forbidden" not in net, result[:5]

# Meeting a loose clock in the initial mapping should still allow a generated adder to compete.
result = measure("lhd/lhd", root, lib, "usyn", "add", 8, True, verify=True,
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
    result = measure("lhd/lhd", root, negative, "usyn", "add", width, True, verify=True, text=rtl,
                     extra=[f"pass.usyn.ware_plan=*={recipe}"])
    assert result[0].startswith("paired-add"), result[:5]

# Increment and decrement have only one nonzero addend bit. In a prefix
# schedule the high columns propagate carry or borrow without generating it.
for recipe, op, high in (("ripple", "+", 8), ("brent", "+", 8), ("carry2", "-", 7), ("brent", "-", 7)):
    rtl = f"module m(input clk, input [7:0] a, input b, output [{high}:0] y); assign y=a{op}b; endmodule"
    result = measure("lhd/lhd", root, lib, "usyn", "add", 8, True, verify=True, text=rtl,
                     extra=[f"pass.usyn.ware_plan=*={recipe}"])
    net = (root / "usyn_add8_1.mapped.v").read_text()
    assert "two " in net and "three " not in net, result[:5]
