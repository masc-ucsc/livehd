# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove each prefix schedule across group boundaries and a partial group."""

from compare import source
from generator_fixture import check

for recipe in ("brent", "sklansky", "han_carlson", "ladner_fischer", "kogge_stone", "cska", "cska_variable", "csla"):
    # Cross several group boundaries and end in a partial group.
    truncated = source("add", 13).replace("[13:0]", "[12:0]")
    check("bsyn", "add", f"paired-add-{recipe}", f"pass.usyn.ware_plan=*={recipe}", rtl=truncated)
