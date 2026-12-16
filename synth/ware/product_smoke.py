# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove unequal and truncated products with paired cells and separate gates."""

from generator_fixture import check, lib, single


def product(a, b, width, signed=True):
    sign = "signed " if signed else ""
    return f"""module m(input clk, input {sign}[{a-1}:0] a, input {sign}[{b-1}:0] b, output {sign}[{width-1}:0] y);
  assign y = a * b;
endmodule
"""


# Equal sign positions combine into one bias bit. Unequal positions
# contribute separately, and truncation can remove just one of them.
for a, b, width in [(4, 4, 8), (3, 5, 8), (3, 6, 5), (5, 5, 6), (5, 3, 11)]:
    check("bsyn", "mul", "paired-product", rtl=product(a, b, width))
check("usyn", "mul", "paired-product-brent", "pass.usyn.ware_plan=*=brent", rtl=product(6, 4, 10))

for library, kind in [(lib, "paired-product"), (single, "gate-product")]:
    full = check("bsyn", "mul", kind, library=library, rtl=product(4, 4, 8, False))
    low = check("bsyn", "mul", kind, library=library, rtl=product(4, 4, 4, False))
    assert "_g_pp_r3_c6_" in full and "_g_pp_r3_c6_" not in low
check("bsyn", "mul", "gate-product", library=single, rtl=product(3, 5, 8))
