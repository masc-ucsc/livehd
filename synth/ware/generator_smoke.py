# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove generated and fallback circuits through both native adapters."""

import re

from compare import source
from generator_fixture import base, cells, check, liberty, root

# An AND/XOR basis can compose a carry even without a compound gate.
# Without XOR or a paired adder the regular mapper is still required.
minimal = root / "minimal.lib"
minimal.write_text(base.read_text().replace("cell(XOR2) {", "cell(XOR2) { dont_use : true;"))

for mapper in ("usyn", "bsyn"):
    check(mapper, "add", "paired-add")
    check(mapper, "mul", "paired-product")
    check(mapper, "rf", "register-file-onehot1")
    check(mapper, "add", "fallback", "synth.adder=rca")
    check(mapper, "mul", "fallback", "synth.multiplier=tree")
    check(mapper, "add", "gate-add", library=base)
    check(mapper, "add", "fallback", library=minimal)
    check(mapper, "add", "paired-add")
    mixed = source("add", 4).replace("a+b", "(a+b)^5'h1b")
    net = check(mapper, "add", "paired-add", rtl=mixed)
    assert "module __ware_sum_" in net
    block, = set(re.findall(r"\b_g_add_[0-9a-f]{8}_\d+\b", net))
    check(mapper, "add", "paired-add-carry1", f"pass.usyn.ware_plan=*=logic,{block}=carry1", rtl=mixed)
    check(mapper, "add", "fallback", "synth.ware.direct=false", rtl=mixed)

# The NAND-only basis still supports arithmetic and binary selection.
# Price the decoded alternative as well, with no legal NOR for its reduction.
nand_only = root / "nand_only.lib"
nand_only.write_text(base.read_text().replace("cell(NOR2) {", "cell(NOR2) { dont_use : true;"))
for kind, recipe in (("add", "gate-add"), ("rf", "register-file-binary")):
    net = check("bsyn", kind, recipe, library=nand_only)
    assert "NOR2 " not in net

# A three-input product can absorb the lane enable and decode each
# eight-word read group. Exercise the incomplete last group too.
decoder = root / "decoder.lib"
decoder.write_text(base.read_text().rstrip()[:-1] + liberty(cells["AND3"]) + "\n}\n")
bank = source("rf", 4).replace("[2:0]", "[4:0]").replace("[0:7]", "[0:25]")
net = check("bsyn", "rf", "register-file-onehot1-wide-mux", library=decoder, rtl=bank)
assert "AND3 _g_rd" in net and "AND3 _g_dec" in net
