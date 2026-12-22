#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Detect accidental coupling between instances or between successive edges."""
import json
import os
import re
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lhd = Path("lhd/lhd").resolve()
tests = Path("lhd/tests")


def run(label, *args, expected=0):
    report = root / (label + ".json")
    cmd = [lhd, *args, "--top", "top", "--workdir", root / "work", "--result-json", report]
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True, check=False)
    assert proc.returncode == expected, (label, proc.stderr[-1200:], proc.stdout[-1200:])
    return json.loads(report.read_text())


def compile_modes(name, source):
    path = root / (name + ".prp")
    path.write_text(source)
    for mode in ("off", "keep", "bypass"):
        run(name + mode, "compile", path, "--set", "compile.clock.optional_gates=" + mode, "--emit-dir", "lg:" + name + mode)


def compare(name, ref, choices, verdict, mode="keep"):
    cmd = ["lec", "--ref", "lg:" + name + ref, "--impl", "lg:" + name + mode, "--set", "formal.effort=proof"]
    if choices:
        cmd += ["--set", "formal.lec.free_bypass=true"]
    if ref == "bypass":
        cmd += ["--set", "formal.lec.hier=false", "--set", "formal.lec.engine=bmc"]
    result = run(f"{name}_{ref}_{choices}_{mode}", *cmd, expected=10 if verdict == "refuted-cex" else 0)
    lec = result["lec"]
    assert lec["verdict"] == verdict, lec
    if verdict == "proven-bounded":
        assert lec["bound"] >= 6
    if choices:
        assert any(f"free_bypass:{choices} " in step for step in result["recipe"]), result
    return result.get("error", {}).get("hint", "")


dual = (tests / "optional_clock_bypass.prp").read_text().split("test top.choices", 1)[0]
compile_modes("dual", dual)
compare("dual", "off", 2, "proven-full")
compare("dual", "keep", 2, "proven-full")

# Ensure reset reaches both lanes even when the parent blocks. Two fixed
# decisions give identical words. A different choice in each lane can
# expose a difference on the first invalid advance.
pair = dual.replace("enable=allow)", "enable=allow or rst)")
pair = pair.replace("q = a.q\n  other = b.q", "q = a.q ^ b.q\n  other = 0")
compile_modes("pair", pair)
compare("pair", "bypass", 0, "proven-bounded")
witness = compare("pair", "bypass", 2, "refuted-cex")
inputs = {(step, gate): value for step, gate, value in re.findall(r"s(\d+)\.__lhd_free_bypass_(\d+)=(\d)", witness)}
assert any(value != inputs.get((step, "1"), value) for (step, gate), value in inputs.items() if gate == "0"), witness

# On edge two the payload can rise only if the first edge held and the
# second loaded. Coupling the two choices hides this counterexample.
compile_modes("history", (tests / "optional_clock_history.prp").read_text())
compare("history", "bypass", 0, "proven-bounded")
witness = compare("history", "bypass", 1, "refuted-cex")
assert "s1.__lhd_free_bypass_0=0" in witness and "s2.__lhd_free_bypass_0=1" in witness, witness

# One shared guard on two words hides this failure when both decisions
# agree. The two calls of lane must each have two independent choices.
words = dual.replace("enable=allow)", "enable=allow or rst)")
words = words.replace("d#[8..<16]", "d#[0..<8]").replace("(hi << 8) | lo", "hi ^ lo")
compile_modes("words", words)
run("words_split", "compile", root / "words.prp", "--set", "compile.clock.optional_gates=split", "--emit-dir", "lg:wordssplit")
compare("words", "bypass", 2, "proven-bounded")
witness = compare("words", "bypass", 4, "refuted-cex", "split")
inputs = {(step, gate): value for step, gate, value in re.findall(r"s(\d+)\.__lhd_free_bypass_(\d+)=(\d)", witness)}
assert any(v != inputs.get((step, str(int(gate) ^ 1)), v) for (step, gate), v in inputs.items()), witness
run("dual_split", "compile", root / "dual.prp", "--set", "compile.clock.optional_gates=split", "--emit-dir", "lg:dualsplit")
compare("dual", "off", 4, "proven-full", "split")

# Identical input bits make the XOR zero under any single decision for
# the whole register. Independent bypass of either lane can expose it.
lanes = """pub mod top(advance:Bool, clk:Clock, d:Bool, rst:Reset, valid:Bool) -> (q:U1@[]) {
  reg payload:U2:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance {
    const pair:U2 = if d { 3 } else { 0 }
    payload = if valid { pair } else { 0b? }
  }
  q = payload#[0] ^ payload#[1]
}
"""
compile_modes("lanes", lanes)
compare("lanes", "bypass", 1, "proven-bounded")
for name in ("lanes", "dual"):
    run(name + "_bits", "compile", root / (name + ".prp"), "--set", "compile.clock.optional_gates=bits", "--emit-dir", "lg:" + name + "bits")
witness = compare("lanes", "bypass", 2, "refuted-cex", "bits")
inputs = {(step, gate): value for step, gate, value in re.findall(r"s(\d+)\.__lhd_free_bypass_(\d+)=(\d)", witness)}
assert any(value != inputs.get((step, "1"), value) for (step, gate), value in inputs.items() if gate == "0"), witness
compare("dual", "off", 32, "proven-full", "bits")

# The typed fill is wrapped in a signed cast. Each low bit remains
# independent, but the higher output bits have to follow the sign bit.
signed = (tests / "optional_clock_signed.prp").read_text().split("test top.", 1)[0]
for width in (8, 73):
    name = f"signed{width}"
    compile_modes(name, signed.replace("S8", f"S{width}").replace("S13", f"S{width + 5}"))
    compare(name, "off", 0, "proven-full", "bypass")
    compare(name, "off", 1, "proven-full")
    run(name + "_bits", "compile", root / (name + ".prp"), "--set", "compile.clock.optional_gates=bits", "--emit-dir", "lg:" + name + "bits")
    compare(name, "off", width, "proven-full", "bits")

# Emitting a saved gate restores the X arm. Slang can put the cast
# around the entire mux, or use a one-arm Hotmux on each scalar lane.
for mode, count in (("keep", 1), ("bits", 8)):
    name = "signed8"
    folder = root / ("rtl_" + mode)
    run("emit_" + mode, "compile", "lg:" + name + mode, "--emit-dir", "verilog:" + str(folder))
    rtl, = folder.glob("*.v")
    assert rtl.read_text().count(" : 'x") == count
    impl = "slang_" + mode
    run(impl, "compile", rtl, "--reader", "slang", "--set", "compile.clock.optional_gates=" + mode, "--emit-dir", "lg:" + name + impl)
    compare(name, "off", count, "proven-full", impl)

folder = root / "pyrope"
run("write_prp", "compile", root / "signed8.prp", "--emit-dir", "pyrope:" + str(folder))
prp, = folder.glob("*.prp")
assert "else { 0b? }" in prp.read_text(), prp.read_text()
run("read_prp", "compile", prp, "--set", "compile.clock.optional_gates=bits", "--emit-dir", "lg:signed8prp")
compare("signed8", "off", 8, "proven-full", "prp")
