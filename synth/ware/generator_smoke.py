# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove generated and fallback circuits through both native adapters."""

import re

from compare import source
from generator_fixture import base, check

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
    block, = set(re.findall(r"\b_g_add_[0-9a-f]{8}_\d+\b", net))
    check(mapper, "add", "paired-add-carry1", f"pass.usyn.ware_plan=*=logic,{block}=carry1", rtl=mixed)
    check(mapper, "add", "fallback", "synth.ware.direct=false", rtl=mixed)
