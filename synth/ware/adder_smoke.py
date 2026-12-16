# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check adder shapes, prefix schedules and local deadlines independently."""

from compare import source
from generator_fixture import check, single

# A relaxed and a tight per-operation deadline choose different points
# from the same library, with unchanged RTL and run-wide clock.
check("bsyn", "add", "paired-add", "pass.usyn.ware_plan=*=auto@20000")
check("bsyn", "add", "paired-add-carry2", "pass.usyn.ware_plan=*=auto@20")

for expr in ("a-b", "a+b+a_cin"):
    rtl = source("add", 4).replace("a+b", expr)
    if "a_cin" in expr:
        rtl = rtl.replace("input clk,", "input clk, input a_cin,")
    check("bsyn", "add", "paired-add", rtl=rtl)
for sign in ("", "signed "):
    unequal = f"module m(input clk, input {sign}[8:0] a, input {sign}[4:0] b, output [9:0] y); assign y=a-b; endmodule"
    check("bsyn", "add", "paired-add-brent", "pass.usyn.ware_plan=*=brent", rtl=unequal)

check("bsyn", "add", "gate-add", library=single)
check("bsyn", "rf", "register-file-binary", library=single)
