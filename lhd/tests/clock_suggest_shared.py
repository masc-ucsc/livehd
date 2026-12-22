#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove suggestions at selected calls without changing shared Pyrope source."""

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
bank = f"""pub mod bank{ports} {{
  reg full:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  reg payload:U32:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance {{
    full = valid_in and !flush
  }}
  if advance and valid_in and !flush {{
    payload = d
  }}
  valid = full
  q = payload
}}
"""
layer = f"""const store = import("lib/bank.bank")
pub mod layer{ports} {{
  const u = store{call}
  valid = u.valid
  q = u.q
}}
"""
wrapper = f"""const mid = import("layer.layer")
pub mod top{ports} {{
  const left = mid{call}
  const right = mid{call.replace("d=d,", "d=d ^ 1,").replace("valid_in=valid_in", "valid_in=!valid_in")}
  valid = left.valid or right.valid
  q = (if left.valid {{ left.q }} else {{ 0 }}) ^ right.q
}}
"""
paths = ["--prove-occurrence", "top.left.u", "--prove-occurrence", "top.right.u"]


def prove(name, files, *options):
    folder = root / name
    for rel, text in files.items():
        src = folder / rel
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
        *options,
    ]
    subprocess.run(cmd, cwd=root, check=True)
    report = json.loads((folder / "work/report.json").read_text())
    run = Path(report["run"])
    assert not (run / "suggestion.diff").read_bytes()
    for rel, text in files.items():
        assert (
            (folder / rel).read_text() == (run / "suggested" / rel).read_text() == text
        )
    assert all(row["bound_only"] for row in report["candidates"])
    if "--generated" in options:
        assert "specialization" not in report
    else:
        assert report["specialization"]["full"]
    return report["candidates"], cmd, run


def check(cmd, valid):
    proc = subprocess.run(
        [*cmd, "--check"], cwd=root, capture_output=True, text=True, check=False
    )
    assert (proc.returncode == 0) == valid and (valid or "stale" in proc.stderr), (
        proc.stderr
    )


files = {"entry.prp": wrapper, "layer.prp": layer, "lib/bank.prp": bank}
generated, _, _ = prove("generated", files, *paths, "--generated")
assert [r["status"] for r in generated] == ["bound-only"] * 2
rows, command, run = prove("leak", files, *paths)
by_name = {row["occurrence"]: row for row in rows}
left, right = by_name["top.left.u"], by_name["top.right.u"]
assert left["definition"] == right["definition"] == "lib/bank.bank"
assert left["span"] == right["span"] and left["span"]["line"] == 7
assert left["isolated_definition"] != right["isolated_definition"]
assert left["status"] == "proven-occurrence" and "0b?" in left["proposal"]
assert len(left["single"]) == 5 and all(p["full"] for p in left["single"].values())
assert right["status"] == "rejected" and right["single"]["keep"]["full"]
for mode in ("off", "bypass", "free", "arbitrary_data"):
    assert right["single"][mode]["witness"]
check(command, True)
check(command[:-2], False)
for invalid in ("top.missing.u", "top.left.u"):
    proc = subprocess.run(
        [*command[:-1], invalid], cwd=root, text=True, capture_output=True, check=False
    )
    assert proc.returncode and "distinct named occurrence" in proc.stderr
for file in (
    run / "isolated/layer.prp",
    run / "proof_specialization.json",
    run / "candidate_1/single/modified/src/lib/bank.prp",
    root / "leak/lib/bank.prp",
):
    original = file.read_bytes()
    file.write_bytes(original + b" ")
    check(command, False)
    file.write_bytes(original)
check(command, True)

# Both callers mask the payload independently. Two choices must survive
# even when both instances came from the same named definition.
masked = wrapper.replace("^ right.q", "^ (if right.valid { right.q } else { 0 })")
rows, _, _ = prove("both", {**files, "entry.prp": masked}, *paths)
assert [row["status"] for row in rows] == ["proven-occurrence"] * 2
joint = rows[1]["joint"]
assert len(joint) == 5 and all(p["full"] for p in joint.values())
assert any("free_bypass:2 " in step for step in joint["free"]["recipe"])

# The two changes are safe separately. Together they can expose stale
# state. The unselected call must remain untouched, even in the proof.
pair = """
pub mod pair(advance:Bool, clk:Clock, x:Bool, y:Bool, rst:Reset) -> (q:Bool@[]) {
  reg a:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  reg b:Bool:[clock_pin=clk, reset_pin=rst, ordering="old"] = false
  if advance {
    a = x
    b = y
  }
  q = a and b
}
pub mod top(advance:Bool, clk:Clock, x:Bool, y:Bool, rst:Reset) -> (q:Bool@[]) {
  const first = pair(advance=advance, clk=clk, x=x, y=y, rst=rst)
  const last = pair(advance=advance, clk=clk, x=!x, y=y, rst=rst)
  q = first.q != last.q
}
"""
rows, _, run = prove("pair", {"entry.prp": pair}, "--prove-occurrence", "top.first")
first = [r for r in rows if r["occurrence"] == "top.first"]
last = [r for r in rows if r["occurrence"] == "top.last"]
assert [r["status"] for r in last] == ["bound-only"] * 2
assert "const last = pair(" in (run / "isolated/entry.prp").read_text()
assert all(p["full"] for r in first for p in r["single"].values())
assert [r["status"] for r in first] == ["proven-occurrence", "rejected-joint"]
assert first[1]["joint"]["free"]["witness"]
assert first[1]["joint"]["arbitrary_data"]["witness"]
