#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The offline analysis must prove each proposal and its composition before writing a diff."""

import json
import os
import subprocess
import sys
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
tool = Path("scripts/clock_suggest.py").resolve()
lhd = Path("lhd/lhd").resolve()

bank = """pub mod top(advance:Bool, clk:Clock, d:U32, rst:Reset, valid_in:Bool) -> (q:U32@[], valid:Bool@[]) {
  reg full:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  reg payload:U32:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance {
    full = valid_in
    payload = d
  }
  valid = full
  q = if full { payload } else { 0 }
}
"""
pair = """pub mod top(advance:Bool, clk:Clock, x:Bool, y:Bool, rst:Reset) -> (q:Bool@[]) {
  reg a:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  reg b:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  if advance {
    a = x
    b = y
  }
  q = a and b
}
"""
counter = """pub mod top(clk:Clock, d:U32, rst:Reset) -> (q:U32@[]) {
  reg payload:U32:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  payload = d
  q = payload
}
"""


def run(tag, text, *opts):
    folder = root / tag
    folder.mkdir()
    source = folder / "bank.prp"
    source.write_text(text)
    cmd = [
        sys.executable,
        tool,
        source,
        "--workdir",
        folder,
        "--lhd",
        lhd,
        "--top",
        "top",
        *opts,
    ]
    subprocess.run(cmd, cwd=root, check=True)
    assert source.read_text() == text
    report = json.loads((folder / "report.json").read_text())
    work = Path(report["run"])
    diff = (work / "suggestion.diff").read_text()
    proposed = (work / "suggested/bank.prp").read_text()
    assert (proposed != text) == bool(diff)
    return report["candidates"], proposed, cmd


def check(cmd, stale=False):
    proc = subprocess.run(
        [*cmd, "--check"], cwd=root, check=False, capture_output=True, text=True
    )
    assert (proc.returncode == 0) != stale and (not stale or "stale" in proc.stderr), (
        proc.stderr
    )


activity = root / "edges.csv"
activity.write_text("advance,rst,valid_in\n1,1,0\n1,0,1\n0,0,0\n1,0,0\n")
rows, updated, command = run("masked", bank, "--activity", activity)
(row,) = rows
assert (
    row["status"] == "accepted" and row["bits"] == [0, 31] and row["span"]["line"] == 6
), row
assert (
    row["hold_unless"] == "advance"
    and row["open_when"] == "valid_in"
    and row["suppressed_word_edges"] == 1
)
assert set(row["single"]) == {"off", "bypass", "keep", "free", "arbitrary_data"}
assert all(proof["full"] for proof in row["single"].values())
assert updated == bank.replace(
    "payload = d", "payload = if valid_in { d } else { 0b? }"
)
again, unchanged, _ = run("replay", updated)
assert not again and unchanged == updated
check(command)
work = Path(json.loads((root / "masked/report.json").read_text())["run"])
diff = work / "suggestion.diff"
original_diff = diff.read_text()
diff.write_text(original_diff + "stale")
check(command, True)
diff.write_text(original_diff)


# A hint changes the induction relation. Reuse a single proof directory
# across all runs and never let that proof leak into an unqualified run.
def compare(hint, expected):
    cmd = [
        lhd,
        "lec",
        "--ref",
        "lg:" + str(work / "reference_lg"),
        "--impl",
        "lg:" + str(work / "candidate_1/single/keep_lg"),
        "--top",
        "top",
        "--set",
        "formal.effort=proof",
        "--set",
        "formal.lec.hier=false",
        "--set",
        "formal.lec.cones=false",
        "--workdir",
        root / "reuse",
        "--result-json",
        root / "proof.json",
    ]
    if hint:
        cmd.extend(["--set", "formal.lec.state_guards=" + hint])
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True, check=False)
    if expected is None:
        error = json.loads((root / "proof.json").read_text())["error"]
        assert (
            proc.returncode == 2
            and error["class"] == "usage"
            and "state_guards" in error["message"]
        ), error
    else:
        assert proc.returncode == 0, proc.stderr
        assert (
            json.loads((root / "proof.json").read_text())["lec"]["verdict"] == expected
        )


compare("", "proven-bounded")
compare("payload:full", "proven-full")
compare("payload:missing", "proven-bounded")
compare("", "proven-bounded")
for broken in ("payload:", "payload:full,payload:full", "payload:full,full:payload"):
    compare(broken, None)

(root / "masked/bank.prp").write_text(bank + "// revision\n")
check(command, True)
(root / "masked/bank.prp").write_text(bank)
activity.write_text("advance,rst,valid_in\n")
check(command, True)
mixed = bank.replace(
    "    payload = d", "  }\n  if advance and valid_in {\n    payload = d"
)
rows, updated, _ = run("mixed", mixed)
assert (
    rows[0]["kind"] == "mixed-guard"
    and "if advance { payload = if valid_in { d } else { 0b? } }" in updated
), rows
assert run("mixed_replay", updated)[1] == updated
escape = bank.replace("if full { payload } else { 0 }", "payload")
rows, updated, _ = run("escape", escape)
assert (
    updated == escape
    and rows[0]["single"]["free"]["witness"]
    and rows[0]["single"]["arbitrary_data"]["witness"]
), rows
rows, updated, _ = run("generated", bank, "--generated")
assert rows[0]["status"] == "bound-only" and updated == bank
rows, updated, _ = run("pair", pair)
assert [r["status"] for r in rows] == ["accepted", "rejected-joint"] and updated.count(
    "0b?"
) == 1, rows
assert all(p["full"] for r in rows for p in r["single"].values())
assert rows[1]["joint"]["bypass"]["full"] and rows[1]["joint"]["free"]["witness"]
assert rows[1]["joint"]["arbitrary_data"]["verdict"] == "refuted-cex"
rows, updated, _ = run("equal", counter, "--compare-data")
assert "if d != payload { payload = d }" in updated and "0b?" not in updated, rows
assert run("equal_replay", updated, "--compare-data")[1] == updated

# D is sampled at the register, after the computation. Comparing to a
# primary operand instead would miscount equal writes.
computed = counter.replace("payload = d", "payload = (d & 127) + 1")
activity.write_text("rst,d,payload.din,payload\n1,0,1,1\n0,128,1,1\n0,5,6,5\n")
rows, updated, _ = run(
    "computed_equal", computed, "--compare-data", "--activity", activity
)
(row,) = rows
assert row["status"] == "accepted" and row["suppressed_word_edges"] == 1
assert (
    row["data_sample"] == "payload.din"
    and row["open_when"] == "((d & 127) + 1) != payload"
)
assert "if ((d & 127) + 1) != payload { payload = (d & 127) + 1 }" in updated
assert "0b?" not in updated and all(p["full"] for p in row["single"].values())
assert run("computed_equal_repeat", updated, "--compare-data")[1] == updated
activity.write_text("rst,d,payload\n0,128,1\n")
rows, _, _ = run("missing_din", computed, "--compare-data", "--activity", activity)
assert rows[0]["suppressed_word_edges"] is None

# The invalid value is hidden on this edge but reaches the next live
# payload through feedback. Bypass alone would accept an unsafe edit.
feedback = bank.replace("payload = d", "payload = payload ^ d")
rows, updated, _ = run("computed_feedback", feedback)
(row,) = rows
assert updated == feedback and row["status"] == "rejected", row
assert row["single"]["bypass"]["full"]
for mode in ("keep", "free", "arbitrary_data"):
    proof = row["single"][mode]
    assert proof["verdict"] == "refuted-cex" and proof["witness"], proof

# One keep gate is enough to implement these writes. The proof must also
# cover bypassing either word independently after physical partitioning.
words = (
    bank.replace("d:U32,", "d:U32, e:U32,")
    .replace(
        "  if advance {",
        "  reg other:U32:[clock_pin=clk, reset_pin=rst, ordering=\"old\"] = 0\n  if advance {",
    )
    .replace("payload = d", "payload = d ^ 7\n    other = e ^ 9")
    .replace("{ payload }", "{ payload ^ other }")
)
rows, updated, _ = run("computed_words", words)
assert len(rows) == 2 and updated.count("0b?") == 2, rows
assert all(row["status"] == "accepted" for row in rows), rows
joint = rows[1]["joint"]
assert all(p["full"] for p in joint.values())
assert any("free_bypass:2 " in step for step in joint["free"]["recipe"])
assert run("computed_words_repeat", updated)[1] == updated
