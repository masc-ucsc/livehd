# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A small lhdfake2n library for the routed clock trials. Those trials compare
margins of a few ps, so the mapper gets one logic gate and one strength: no
change in how it prices gates can move the layouts."""

import re
from pathlib import Path

TECH = Path("tech/lhdfake2n/sized")


def placement(data_fanout=16, hold=1):
    """Fanout limits change the buffer trees and the clock leaves, so they stay
    fixed along with the core and its capacity. The data trees stay virtual, so
    the layouts do not follow how the mapper builds them. The hold reserve
    follows the gate delays, which are a few ps here."""
    return (
        "synth.backsynth.virtual_buffers=true",
        f"synth.clock.fallback.hold_percent={hold}",
        "synth.place.utilization=0.30",
        "synth.place.legroute.plan.dense=false",
        "synth.wire_spread=none",
        f"synth.fanout.max={data_fanout}",
        "synth.fanout.reset_max=18",
        "synth.fanout.clock_max=8",
    )


def cell(text, name):
    """The `cell(name) { ... }` group of a Liberty file."""
    start = text.index(f"cell({name})")
    depth = 0
    for end in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[end], 0)
        if depth == 0:
            return text[start : end + 1] + "\n"
    raise ValueError(f"unbalanced Liberty cell {name}")


def library(root, buffer="BUF_X1", gate="CG_X1", more=()):
    """Write root/clock.lib and root/clock.lef. Returns the Liberty file, the
    technology LEF and the cell LEF. A strong buffer next to a weak clock gate
    makes private copies of the gate worth their area. `more` names other cells."""
    names = ["TIE0", "TIE1", "INV_X1", buffer, "NAND2_X1", "FD_X1", gate, *more]
    text = (TECH / "cells.lib").read_text()
    lib, lef = root / "clock.lib", root / "clock.lef"
    lib.write_text(text[: text.index("cell(")] + "".join(cell(text, n) for n in names) + "}\n")
    text = (TECH / "cells.lef").read_text()
    macros = [re.search(rf"^MACRO {n}\n.*?^END {n}\n", text, re.M | re.S)[0] for n in names]
    lef.write_text(text[: text.index("MACRO ")] + "\n".join(macros) + "\nEND LIBRARY\n")
    return lib, (TECH / "tech.lef").resolve(), lef


def fastest_legal(report):
    """The clock trial that must be published: the best setup slack among the accepted ones."""
    legal = [t for t in report["trials"] if not t["reject"]]
    return max(legal, key=lambda t: t["setup_ps"])["mode"] if legal else None
