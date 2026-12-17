# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Exercise local fixture generation and the complete RC comparison on a small design."""
import csv
import os
from pathlib import Path

from rcx import main

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
generate = [str(root), "--blocks"]
main([*generate, "add8", "mul4", "rf4"])
for name in ("add8", "mul4", "rf4"):
    assert "module m(" in (root / name / "m.v").read_text()
    assert "[get_ports clk]" in (root / name / "m.sdc").read_text()
assert not (root / "derived.rules").exists()
main([*generate, "logic8", "--run", "--lhd", "lhd/lhd", "--liberty", str(tech / "cells.lib"),
      "--lef", f"{tech}/tech.lef,{tech}/cells.lef"])
folder = root / "logic8"
with (folder / "errors.csv").open() as f:
    rows = list(csv.DictReader(f))
assert {r["stage"] for r in rows} == {"synth", "place", "gr"}
assert any(float(r["dr_ff"]) > 0 and float(r["dr_ohm"]) > 0 for r in rows)
assert "Histograms" in (folder / "comparison.txt").read_text()
with (root / "summary.csv").open() as f:
    groups = list(csv.DictReader(f))
assert {g["kind"] for g in groups} == {"clock", "signal"}
assert sum(int(g["nets"]) for g in groups) == len(rows)
