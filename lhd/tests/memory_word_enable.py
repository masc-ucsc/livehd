#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Repeated whole-word banks share lowering and keep independent state."""

import json
import os
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
src = root / "banks.prp"
src.write_text("""pub mod banks(wa:U1, wb:U1, a:U40, b:U40, we:U1, we2:U1, ra:U1)
    -> (q:U40@[0], r:U40@[0], s:U40@[0]) {
  const all = 0xffffffffff
  mut x = __memory((const addr=(ra,wa,wb), const bits=40, const size=2, const din=(0,a,b),
                    const enable=(1,we*all,we2*all), const fwd=false,
                    const `type`=0, const wensize=40, const rdport=(1,0,0)))
  mut y = __memory((const addr=(ra,wa,wb), const bits=40, const size=2, const din=(0,b,a),
                    const enable=(1,we*all,we2*all), const fwd=false,
                    const `type`=0, const wensize=40, const rdport=(1,0,0)))
  mut z = __memory((const addr=(ra,wa,wb), const bits=40, const size=2, const din=(0,a,b),
                    const enable=(1,we*all,we2*0x0fffffffff), const fwd=false,
                    const `type`=0, const wensize=40, const rdport=(1,0,0)))
  q = x[0]
  r = y[0]
  s = z[0]
}
""")


def run(*args):
    return subprocess.run(["lhd/lhd", *args], check=True, text=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE).stderr


work = root / "map"
log = run("synth", src, "--top", "banks.banks", "--workdir", work,
          "--set", f"synth.liberty={lib}", "--set", "synth.memory=flops",
          "--set", "synth.covers=false", "--set", "synth.backsynth.rounds=0", "-d", "memory-word-enable")
assert log.count('"code":"memory-word-enable"') == 2, log
# Both complete masks use one import. The bank with one partial port needs its own.
imports = sum(p.read_text().count("Executing yosys2lg pass") for p in (work / "logs").glob("*pass_bsyn*.log"))
assert imports == 2, imports
run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "library")
report = root / "proof.json"
run("lec", "--ref", f"lg:{work}/synth/lg", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "banks.banks", "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", report)
assert json.loads(report.read_text())["lec"]["verdict"] == "proven-full"

# A whole word, a single lane and a variable mask can collide. Check
# write priority against the native memory as well as the loop bounds.
mixed = root / "mixed.prp"
mixed.write_text("""pub mod mixed(ra:U1, wa:U1, wb:U1, a:U8, b:U8, c:U8, word:U1, lanes:U8)
    -> (q:U8@[0]) {
  mut x = __memory((const addr=(ra,wa,wb,wa,wb,wa), const bits=8, const size=2, const din=(0,a,b,c,a,b),
                    const enable=(1,word*0xff,lanes & 0x20,lanes,lanes & 0x81,lanes & 0x02), const fwd=false,
                    const `type`=0, const wensize=8, const rdport=(1,0,0,0,0,0)))
  q = x[0]
}
""")
mixed_work = root / "mixed_work"
env = dict(os.environ, TMPDIR=str(root), LHD_MEMORY_KEEP_SCRATCH="1")
subprocess.run(["lhd/lhd", "synth", mixed, "--top", "mixed.mixed", "--workdir", mixed_work,
                "--set", f"synth.liberty={lib}", "--set", "synth.memory=flops",
                "--set", "synth.covers=false", "--set", "synth.backsynth.rounds=0"], env=env, check=True, stdout=subprocess.DEVNULL)
rtl, = root.glob("lhd-memory-*/*/*_blasted.v")
wrapper = rtl.read_text()
assert ".LIMIT_0(1) ,.SPAN_0(8)" in wrapper
assert ".FIRST_1(5) ,.LIMIT_1(6)" in wrapper and ".FIRST_4(1) ,.LIMIT_4(2)" in wrapper
assert ".LIMIT_2(" not in wrapper and ".LIMIT_3(" not in wrapper
run("lec", "--ref", f"lg:{mixed_work}/synth/lg", "--impl", f"lg:{mixed_work}/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "mixed.mixed", "--set", "formal.effort=proof", "--workdir", root / "mixed_proof", "--result-json", report)
assert json.loads(report.read_text())["lec"]["verdict"] == "proven-full"
