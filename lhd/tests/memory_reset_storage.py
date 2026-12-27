#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A memory lowered to registers keeps its reset however its storage is split.

A memory that is read, loaded or reset as a whole is emitted as one packed
register, and the importer lands it as words, ranges or single bits. Every piece
must be reset and must keep its array position, or the netlist ignores a reset
that arrives after a write and LEC cannot relate the array to its registers.
"""

import json
import os
import subprocess
import sys
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
src = root / "banks.prp"
src.write_text("""pub mod banks(we:U1, we2:U1, load:U1, be:U2, wa:U2, wb:U2, wc:U3, wd:U8, we_d:U7, d:[4]U8)
    -> (word:U32@[0], ports:U28@[0], lanes:U32@[0], bits:U8@[0], one:U8@[0], bulk:U32@[0]) {
  reg m_word:[4]U8 = 0xA5
  reg m_ports:[4]U7:[async=true] = 0x25
  reg m_lanes:[4]U8 = 0x96
  reg m_bits:[8]U1 = 1
  reg m_one:[1]U8 = 0x3C
  reg m_bulk:[4]U8 = 0x5A
  word  = m_word#[..]
  ports = m_ports#[..]
  lanes = m_lanes#[..]
  bits  = m_bits#[..]
  one   = m_one#[..]
  bulk  = m_bulk#[..]
  if we == 1 {
    m_word[wa] = wd
    m_ports[wa] = we_d
    m_bits[wc] = wd#[0]
    m_one[0] = wd
  }
  if we2 == 1 { m_ports[wb] = wd#[0..<7] }
  if be#[0] == 1 { m_lanes[wa]#[0..<4] = wd#[0..<4] }
  if be#[1] == 1 { m_lanes[wa]#[4..<8] = wd#[4..<8] }
  if load == 1 { m_bulk = d } elif we == 1 { m_bulk[wa] = wd }
}
""")


def run(*args, ok=True):
    out = subprocess.run(["lhd/lhd", *map(str, args)], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if ok and out.returncode:
        sys.exit(f"lhd {' '.join(map(str, args))}\n{out.stdout[-4000:]}")
    return out.stdout


def verdict(tag, *args, ok=True):
    report = root / f"{tag}.json"
    run("lec", *args, "--set", "formal.effort=proof", "--workdir", root / tag, "--result-json", report, ok=ok)
    return json.loads(report.read_text())["lec"]["verdict"]


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "library")
for mapper in ("bsyn", "abc"):
    work = root / mapper
    run("synth", src, "--top", "banks.banks", "--workdir", work, "--set", f"synth.liberty={lib}",
        "--set", "synth.memory=flops", "--set", f"synth.mapper={mapper}", "--set", "synth.covers=false")
    got = verdict(f"{mapper}_lec", "--ref", f"lg:{work}/synth/lg", "--impl", f"lg:{work}/synth/net",
                  "--lib", f"lg:{root}/cells", "--top", "banks.banks")
    assert got == "proven-full", f"{mapper}: {got}"

# The same array without its reset. The first design writes while the reset is
# asserted, which refutes. The second one blocks those writes and powers on at the
# reset value, so it differs only when a second reset arrives after a write. The
# bounded run releases the reset once and does not see that: the word must stay
# `proven-bounded` (or refute), never an unbounded proof.
one = root / "one.prp"
one.write_text("""pub mod one(we:U1, wa:U1, wd:U4) -> (q:U8@[0]) {
  reg m:[2]U4 = 0xA
  q = m#[..]
  if we == 1 { m[wa] = wd }
}
""")
for tag, gate, power_on in (("writes", "we", ""), ("blocked", "we && !reset", " = 8'hAA")):
    bad = root / f"{tag}.v"
    bad.write_text(f"""module \\one.one (input clock, input reset, input we, input wa, input [3:0] wd, output [7:0] q);
  reg [7:0] m{power_on};
  assign q = m;
  always @(posedge clock) if ({gate}) m[wa*4 +: 4] <= wd;
endmodule
""")
    got = verdict(tag, "--ref", one, "--impl", bad, "--top", "one.one", ok=False)
    print(tag, got)
    assert got != "proven-full", f"{tag}: an array without its reset was proven"
    if tag == "writes":
        assert got.startswith("refuted"), got
