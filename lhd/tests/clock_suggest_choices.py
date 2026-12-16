#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check disjunctions in both the retained stall and optional valid guards."""

import json
import os
import subprocess
import sys
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"]).resolve()
tool = Path("scripts/clock_suggest.py").resolve()
lhd = Path("lhd/lhd").resolve()
design = """pub mod top(advance:Bool, replay:Bool, clk:Clock, d:U32, flush:Bool, rst:Reset, from_a:Bool, from_b:Bool) -> (q:U32@[], valid:Bool@[]) {
  reg full:Bool:[clock_pin=clk, reset_pin=rst] = false
  reg payload:U32:[clock_pin=clk, reset_pin=rst] = 0
  if advance or replay {
    full = (from_a or from_b) and !flush
  }
  if (replay or advance) and (from_b or from_a) and !flush {
    payload = d
  }
  valid = full
  q = if full { payload } else { 0 }
}
"""
activity = root / "inputs.csv"
activity.write_text(
    "advance,replay,rst,from_a,from_b,flush\n"
    "1,0,1,0,0,0\n0,0,0,0,0,0\n1,0,0,0,1,0\n0,1,0,1,0,0\n"
    "0,1,0,0,0,0\n1,0,0,1,1,1\n"
)


def analyze(tag, text):
    folder = root / tag
    folder.mkdir()
    src = folder / "bank.prp"
    src.write_text(text)
    subprocess.run(
        [
            sys.executable,
            tool,
            src,
            "--lhd",
            lhd,
            "--top",
            "top",
            "--workdir",
            folder,
            "--activity",
            activity,
        ],
        cwd=root,
        check=True,
    )
    report = json.loads((folder / "report.json").read_text())
    work = Path(report["run"])
    assert src.read_text() == text
    proposed = (work / "suggested/bank.prp").read_text()
    assert bool((work / "suggestion.diff").read_text()) == (proposed != text)
    return report["candidates"], proposed


rows, updated = analyze("choices", design)
(row,) = rows
assert row["status"] == "accepted" and row["kind"] == "mixed-guard", row
assert row["hold_unless"] == "(advance or replay)"
assert row["open_when"] == "(from_a or from_b) and !flush"
assert row["suppressed_word_edges"] == 2
assert set(row["single"]) == {"off", "bypass", "keep", "free", "arbitrary_data"}
assert all(p["full"] for p in row["single"].values())
assert (
    "if (advance or replay) { payload = if (from_a or from_b) and !flush { d } else { 0b? } }"
    in updated
)
assert analyze("again", updated) == ([], updated)

# The guard still matches but the unmasked reader observes the previous word.
escape = design.replace("if full { payload } else { 0 }", "payload")
rows, unchanged = analyze("escape", escape)
assert unchanged == escape and rows[0]["status"] == "rejected", rows
assert rows[0]["single"]["free"]["witness"]
assert rows[0]["single"]["arbitrary_data"]["witness"]

# The same literals under different operators cannot justify a mixed edit.
mismatch = design.replace("(from_b or from_a)", "from_b and from_a")
assert analyze("mismatch", mismatch) == ([], mismatch)
