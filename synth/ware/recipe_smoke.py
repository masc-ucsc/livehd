# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check the carry schedules and per-operation plan overrides."""

import re

from generator_fixture import check, no_lookahead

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
# With neither AOI nor OAI, the requested carry tree still exists.
net = check("bsyn", "add", "paired-add-carry1", "pass.usyn.ware_plan=*=carry1", library=no_lookahead)
assert "_g_cla_" in net
