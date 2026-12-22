#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Fill choices at storage inputs that cannot take an optional clock."""

import json
import os
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lhd = Path("lhd/lhd").resolve()


def run(label, *args, expected=0):
    report = root / (label + ".json")
    cmd = [lhd, *args, "--top", "top", "--workdir", root / "work", "--result-json", report]
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
    assert proc.returncode == expected, (label, proc.stderr[-1200:], proc.stdout[-1200:])
    return json.loads(report.read_text())


def compile_case(name, text, variant, mode="off"):
    source = root / (name + ".prp")
    source.write_text(text)
    label = name + "_" + variant
    log = root / (label + ".jsonl")
    run(label, "compile", source, "--set", "compile.clock.optional_gates=" + mode,
        "--emit-dir", "lg:" + label, "--emit", "diagnostics:" + str(log))
    records = [json.loads(line) for line in log.read_text().splitlines()]
    return [r["message"] for r in records if r["code"] == "optional-clock-decision"]


def compare(name, ref, impl, *args, refuted=False):
    label = f"{name}_{ref}_{impl}" + ("_zero" if args else "")
    result = run(label, "lec", "--ref", "lg:" + name + "_" + ref, "--impl", "lg:" + name + "_" + impl,
                 "--set", "formal.effort=proof", *args, expected=10 if refuted else 0)
    lec = result["lec"]
    if refuted:
        assert lec["verdict"] == "refuted-cex", lec
    else:
        assert lec["verdict"] == "proven-full" and not lec["bounded"], lec
        assert not lec["trusted_definitions"] and not lec["ignored_memories"], lec


def check(name, source, plain, reason, count):
    assert not compile_case(name, source, "off")
    compile_case(name, plain, "plain")
    for mode in ("keep", "bypass"):
        decisions = compile_case(name, source, mode, mode)
        assert sum(f"action=bypass reason={reason} gate=-" in row for row in decisions) == count, decisions
        assert any(f"groups_created=0 words_kept=0 words_bypassed={count}" in row for row in decisions)
        # The X specification permits several implementations. Compare to
        # an explicit load too, to prove which one actually reached storage.
        compare(name, "off", mode)
        compare(name, "plain", mode)


latch = """pub mod top(en:Bool, d:U8, v:Bool) -> (q:U8@[0]) {
  reg p:U8:[latch=true, reset_pin=false] = 0b?
  if en { p = if v { d } else { 0b? } }
  q = p
}
"""
check("lat", latch, latch.replace("if v { d } else { 0b? }", "d"), "latch", 1)

# A complete concatenation and a masked update of a held word. In the
# second word the upper nibble can load only while seed is asserted.
slices = """pub mod top(clk:Clock, en:Bool, v:Bool, seed:Bool, lo:U4, hi:U4) -> (q:U8@[], z:U8@[]) {
  reg a:U8:[clock_pin=clk, reset_pin=false, ordering="old"] = 0b?
  reg b:U8:[clock_pin=clk, reset_pin=false, ordering="old"] = 0b?
  if en {
    a#[0..<4] = if v { lo } else { 0b? }
    a#[4..<8] = hi
    b#[0..<4] = if v { lo } else { 0b? }
  }
  if seed { b#[4..<8] = hi }
  q = a
  z = b
}
"""
plain = slices.replace("if v { lo } else { 0b? }", "lo")
check("slices", slices, plain, "partial-word", 2)
compile_case("slices", plain.replace("if seed", "if !seed"), "bad_hold")
compare("slices", "off", "bad_hold", refuted=True)

memory = """pub mod top(clk:Clock, wr:Bool, wr2:Bool, wa:U2, wb:U2, r:U2, d:U8, b:U8, v:Bool) -> (q:U8@[0]) {
  reg mem:[4]U8:[ordering="old", reset_pin=false] = 0b?
  if wr { mem[wa] = if v { d } else { 0b? } }
  if wr2 { mem[wb] = if v { 0b? } else { b } }
  q = mem[r]
}
"""
plain = memory.replace("if v { d } else { 0b? }", "d").replace("if v { 0b? } else { b }", "b")
check("mem", memory, plain, "memory-write", 2)
for label, wrong in (("data", plain.replace("= b }", "= d }")),
                     ("enable", plain.replace("if wr2", "if !wr2")),
                     ("address", plain.replace("mem[wb]", "mem[wa]"))):
    compile_case("mem", wrong, label)
    compare("mem", "off", label, refuted=True)

# Neither a concrete-zero reference nor the implementation gets a free X.
compare("mem", "off", "keep", "--set", "formal.lec.gold_x=zero", refuted=True)
compare("mem", "plain", "off", refuted=True)
compile_case("mem", memory.replace("0b? }", "0ub0??????? }"), "partial")
compare("mem", "partial", "keep", refuted=True)

# With independent valid bits both writes can be required on a collision.
# Signed fills retain a full-width cast. Reversing the writes or
# changing the reset value must break induction.
reset_bank = memory.replace("v:Bool", "rst:Reset, v:Bool, alt:Bool").replace("if v { 0b? }", "if alt { 0b? }")
reset_bank = reset_bank.replace("reset_pin=false] = 0b?", "reset_pin=rst] = 0").replace("U8", "S8")
loads = reset_bank.replace("if v { d } else { 0b? }", "d").replace("if alt { 0b? } else { b }", "b")
compile_case("collision", reset_bank, "off")
compile_case("collision", loads, "plain")
compare("collision", "off", "plain")
signed_choices = compile_case("collision", reset_bank.replace("0b?", "0sb?"), "sign", "keep")
assert sum("action=unmatched reason=partial-unknown" in row for row in signed_choices) == 2, signed_choices
stores = "  if wr { mem[wa] = d }\n  if wr2 { mem[wb] = b }"
compile_case("collision", loads.replace(stores, "\n".join(reversed(stores.splitlines()))), "order")
compile_case("collision", loads.replace("rst] = 0", "rst] = 1"), "reset")
for variant in ("order", "reset"):
    compare("collision", "off", variant, refuted=True)


# The sim cost model can select between two updated words sharing a base,
# while synthesis selects only the replacement nibble. Exercise both writes,
# both holds and a high-nibble update coincident with a disabled low write.
def simulate(name, source, drive, probes):
    path = root / (name + ".prp")
    path.write_text(source + "\ntest top.ports {\n  mut dut = top\n  tick 64 {\n" + drive + "\n    step\n  }\n}\n")
    result = run("sim_" + name, "sim", path, "--seed", "2529", "--set", "sim.init_zero=true",
                 "--set", "compile.clock.optional_gates=keep", "--probe", probes, "--probe-from", "0", "--probe-to", "63")
    test, = result["tests"]
    assert test["status"] == "pass" and test["sim_cycles"] == 64
    rows = result["debug"]["probe"]["rows"]
    assert [row["cycle"] for row in rows] == list(range(64))
    return rows


rows = simulate("slices", slices, """    dut.en = clock#[0..<2] != 1
    dut.v = clock#[1] == 1
    dut.seed = clock#[0..<3] == 0 or clock#[0..<3] == 5
    dut.lo = clock#[0..<4]
    dut.hi = 15 - clock#[0..<4]""", "dut.a,dut.b")
a = b = 0
for cycle, row in enumerate(rows):
    lo = cycle % 16
    hi = (15 - lo) << 4
    if cycle % 4 != 1:
        a = hi | lo
        b = (b & 0xf0) | lo
    if cycle % 8 in (0, 5):
        b = hi | (b & 15)
    assert (row["dut.a"], row["dut.b"]) == (a, b), (cycle, row, a, b)

rows = simulate("lat", latch, """    dut.en = clock#[0..<2] < 2
    dut.v = clock#[2] == 0
    dut.d = clock + 1""", "dut.p")
held = 0
for cycle, row in enumerate(rows):
    if cycle % 4 < 2:
        held = cycle + 1
    assert row["dut.p"] == held

rows = simulate("mem", memory, """    dut.wr = clock#[0..<2] != 2
    dut.wr2 = clock#[0..<2] == 0
    dut.wa = clock#[1..<3]
    dut.wb = clock#[1..<3]
    dut.r = clock#[1..<3]
    dut.d = 64 + clock
    dut.b = 128 + clock
    dut.v = clock#[2] == 0""", "dut.q")
words = [0] * 4
for cycle, row in enumerate(rows):
    addr = (cycle // 2) % 4
    assert row["dut.q"] == words[addr], (cycle, row, words)
    if cycle % 4 != 2:
        words[addr] = 64 + cycle
    if cycle % 4 == 0:
        words[addr] = 128 + cycle
