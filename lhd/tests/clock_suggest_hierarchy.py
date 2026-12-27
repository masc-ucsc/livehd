#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check source binding and whole-design proofs through Pyrope instance boundaries."""

import json
import os
import subprocess
import sys
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"]).resolve()
tool = Path("scripts/clock_suggest.py").resolve()
lhd = Path("lhd/lhd").resolve()
ports = "(advance:Bool, clk:Clock, d:U32, flush:Bool, rst:Reset, valid_in:Bool) -> (q:U32@[], valid:Bool@[])"
call = "(advance=advance, clk=clk, d=d, flush=flush, rst=rst, valid_in=valid_in)"
leaf = (
    f"pub mod bank{ports}"
    + """ {
  reg full:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  reg payload:U32:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance {
    full = valid_in and !flush
  }
  if advance and valid_in and !flush {
    payload = d
  }
  valid = full
  q = payload
}
"""
)
layer = f"""const store = import("lib/bank.bank")
pub mod layer{ports} {{
  const u = store{call}
  valid = u.valid
  q = u.q
}}
"""
wrapper = f"""const mid = import("layer.layer")
pub mod top{ports} {{
  const stage_a = mid{call}
  valid = stage_a.valid
  q = if stage_a.valid {{ stage_a.q }} else {{ 0 }}
}}
"""
samples = root / "samples.csv"
samples.write_text(
    "stage_a.u.advance,stage_a.u.rst,stage_a.u.valid_in,stage_a.u.flush\n"
    "1,1,0,0\n1,0,1,0\n0,0,0,1\n1,0,1,1\n1,0,0,0\n"
)


def analyze(tag, files, *opts):
    folder = root / tag
    for name, text in files.items():
        src = folder / name
        src.parent.mkdir(parents=True, exist_ok=True)
        src.write_text(text)
    cmd = [
        sys.executable,
        tool,
        folder / "entry.prp",
        "--top",
        "top",
        "--lhd",
        lhd,
        "--workdir",
        folder / "work",
        *opts,
    ]
    subprocess.run(cmd, cwd=root, check=True)
    report = json.loads((folder / "work/report.json").read_text())
    run = Path(report["run"])
    for name, text in files.items():
        assert (folder / name).read_text() == text
    proposed = {name: (run / "suggested" / name).read_text() for name in files}
    diff = (run / "suggestion.diff").read_text()
    assert (proposed != files) == bool(diff)
    return report["candidates"], proposed, diff, cmd


def fresh(cmd, expected):
    result = subprocess.run(
        [*cmd, "--check"], cwd=root, text=True, capture_output=True, check=False
    )
    assert (not result.returncode) == expected and (
        expected or "stale" in result.stderr
    ), result.stderr


files = {"entry.prp": wrapper, "layer.prp": layer, "lib/bank.prp": leaf}
if sys.argv[1:] != ["readers"]:
    # The raw payload escapes the child and middle module. Only the actual
    # caller masks it. A leaf-only proof cannot establish this opportunity.
    rows, proposal, diff, command = analyze("deep", files, "--activity", samples)
    (row,) = rows
    assert row["status"] == "accepted" and row["occurrence"] == "top.stage_a.u", row
    assert row["definition"] == "lib/bank.bank" and row["span"]["line"] == 7
    assert row["kind"] == "mixed-guard" and row["hold_unless"] == "advance"
    assert row["open_when"] == "valid_in and !flush" and row["suppressed_word_edges"] == 2
    assert set(row["single"]) == {"off", "keep", "bypass", "free", "arbitrary_data"}
    assert all(proof["full"] for proof in row["single"].values())
    assert (
        diff.startswith("--- a/lib/bank.prp\n+++ b/lib/bank.prp\n")
        and diff.count("--- ") == 1
    )
    assert "if advance { payload = if valid_in and !flush { d } else { 0b? } }" in diff
    assert not analyze("again", proposal)[2]
    fresh(command, True)
    for name in ("layer.prp", "lib/bank.prp"):
        src = root / "deep" / name
        src.write_text(files[name] + "// edited dependency\n")
        fresh(command, False)
        src.write_text(files[name])
    fresh(command, True)

    # An unguarded reader in a different definition invalidates the same edit.
    escape = wrapper.replace("if stage_a.valid { stage_a.q } else { 0 }", "stage_a.q")
    rows, _, diff, _ = analyze("escape", {**files, "entry.prp": escape})
    assert not diff and rows[0]["status"] == "rejected", rows
    assert (
        rows[0]["single"]["free"]["witness"]
        and rows[0]["single"]["arbitrary_data"]["witness"]
    )

    # Sharing a parent also shares every descendant. Never rewrite a common
    # definition even when all callers individually mask the value.
    shared = wrapper.replace(
        "  valid = stage_a.valid",
        f"  const second = mid{call.replace('d=d,', 'd=d ^ 1,')}\n  valid = stage_a.valid",
    ).replace("{ stage_a.q }", "{ stage_a.q ^ second.q }")
    rows, _, diff, _ = analyze(
        "shared", {**files, "entry.prp": shared}, "--activity", samples
    )
    assert not diff and all(r["status"] == "bound-only" for r in rows), rows
    assert {r["occurrence"]: r["suppressed_word_edges"] for r in rows} == {
        "top.stage_a.u": 2,
        "top.second.u": None,
    }, rows

    # The same three definitions in a single file have different absolute
    # source spans. Instrumenting a call must not change another module's ports.
    combined = (
        leaf
        + layer.split("\n", 1)[1].replace("store(", "bank(")
        + wrapper.split("\n", 1)[1].replace("mid(", "layer(")
    )
    rows, _, diff, _ = analyze("same_file", {"entry.prp": combined})
    assert rows[0]["status"] == "accepted" and rows[0]["definition"] == "entry.bank", rows
    assert diff.startswith("--- a/entry.prp\n")

if sys.argv[1:] == ["binding"]:
    raise SystemExit(0)

# Identical register and file names in two distinct definitions need
# different induction guards, independent words and a joint proof.
parallel = f"""const left_bank = import("left/bank.bank")
const right_bank = import("right/bank.bank")
pub mod top{ports} {{
  const a = left_bank{call}
  const b = right_bank{call.replace("valid_in=valid_in", "valid_in=!valid_in")}
  valid = a.valid or b.valid
  q = (if a.valid {{ a.q }} else {{ 0 }}) ^ (if b.valid {{ b.q }} else {{ 0 }})
}}
"""
rows, _, diff, _ = analyze(
    "parallel", {"entry.prp": parallel, "left/bank.prp": leaf, "right/bank.prp": leaf}
)
assert {r["occurrence"] for r in rows} == {"top.a", "top.b"}, rows
assert all(r["status"] == "accepted" for r in rows), rows
assert all(proof["full"] for proof in rows[1]["joint"].values())
assert any("free_bypass:2 " in step for step in rows[1]["joint"]["free"]["recipe"])
assert "--- a/left/bank.prp" in diff and "--- a/right/bank.prp" in diff

# A prior unsigned unknown in another file can mask a conflict under
# refinement. Keep the proposal bound to its occurrence for manual review.
prior = wrapper.replace("else { 0 }", "else { 0ub0000000? }")
rows, _, diff, _ = analyze("unknown", {**files, "entry.prp": prior})
assert rows[0]["status"] == "bound-only" and not diff

# Even when q stays masked, a flush can capture stale data in another
# register. The original mixed guard and the retained gate both hold.
# A bypass can expose a different sticky flag several cycles later.
for protected in (False, True):
    reader = "flush and stage_a.q != 0"
    if protected:
        reader = "flush and stage_a.valid and stage_a.q != 0"
    sticky = wrapper.replace(
        "  valid = stage_a.valid\n",
        f"""  reg sticky:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  if {reader} {{
    sticky = true
  }}
  valid = sticky
""",
    )
    rows, _, diff, _ = analyze(
        "guarded" if protected else "sticky", {**files, "entry.prp": sticky}
    )
    result = rows[0]["single"]
    assert bool(diff) == protected and result["keep"]["full"], rows
    if protected:
        assert len(result) == 5 and all(p["full"] for p in result.values())
    else:
        assert rows[0]["status"] == "rejected"
        for mode in ("off", "bypass", "free", "arbitrary_data"):
            assert (
                result[mode]["verdict"] == "refuted-cex" and result[mode]["witness"]
            ), result

# The data expression is copied intact through a mixed guard edit. The
# decision still depends on every caller, including the sticky reader.
computed = {
    **files,
    "lib/bank.prp": leaf.replace("payload = d", "payload = (d ^ 7) & 127"),
}
rows, proposal, diff, _ = analyze("computed", computed, "--activity", samples)
(row,) = rows
assert row["status"] == "accepted" and row["data_expression"] == "(d ^ 7) & 127"
assert row["occurrence"] == "top.stage_a.u" and row["suppressed_word_edges"] == 2
assert (
    "if advance { payload = if valid_in and !flush { (d ^ 7) & 127 } else { 0b? } }"
    in diff
)
assert len(row["single"]) == 5 and all(p["full"] for p in row["single"].values())
assert not analyze("computed_repeat", proposal)[2]
unsafe = wrapper.replace(
    "  valid = stage_a.valid\n",
    """  reg remembered:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  if flush and stage_a.q != 0 {
    remembered = true
  }
  valid = remembered
""",
)
rows, _, diff, _ = analyze("computed_sticky", {**computed, "entry.prp": unsafe})
(row,) = rows
assert not diff and row["status"] == "rejected" and row["single"]["keep"]["full"]
for mode in ("bypass", "free", "arbitrary_data"):
    proof = row["single"][mode]
    assert proof["verdict"] == "refuted-cex" and proof["witness"], proof
