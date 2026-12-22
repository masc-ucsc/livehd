#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""One source, two physical choices, and a hold that neither choice may drop."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, 'lhd/tests')
from sky130_fixture import seq_library  # noqa: E402

root = Path(os.environ["TEST_TMPDIR"])
compiler = Path("lhd/lhd").resolve()
fixture = Path("inou/prp/tests/equiv/fill_payload.prp")
source = root / fixture.name
source.write_bytes(fixture.read_bytes())
lib, _ = seq_library(root)
setting = "compile.clock.optional_gates="
sdc = root / "signals.sdc"
sdc.write_text("create_clock -name clk -period 2 [get_ports clk]\n"
               "set_input_delay -clock clk 0.3 [get_ports {advance d valid_in rst}]\n"
               "set_output_delay -clock clk 0.1 [all_outputs]\n")


def run(label, *args, work=None, expected=0):
    report = root / (label + ".json")
    cmd = [compiler, *args, "--workdir", root / ("w_" + (work or label)), "--result-json", report]
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True, check=False)
    if "-d" not in cmd:
        assert "optional-clock-decision" not in proc.stderr and "optional-clock-map" not in proc.stderr
    assert proc.returncode == expected, (cmd, proc.returncode, proc.stdout[-1500:], proc.stderr[-1500:])
    return json.loads(report.read_text())


def prove(label, ref, impl, *args, refuted=False):
    result = run(label, "lec", "--impl", "lg:" + impl, "--ref", "lg:" + ref, "--top", "top",
                 "--set", "formal.effort=proof", *args, expected=10 if refuted else 0)
    lec = result["lec"]
    if refuted:
        assert lec["verdict"] == "refuted-cex", lec
    else:
        assert lec["verdict"] == "proven-full" and not lec["bounded"], lec
    return result


run("models", "pass", "liberty", "gensim", lib, "--emit-dir", "lg:models")
# Reuse the same workdir. Neither the old X nor an earlier concrete
# implementation may escape the cache after changing the mode.
for mode in ["off", "keep", "bypass"]:
    flags = ["--set", setting + mode] if mode != "off" else []
    run(mode, "compile", source, "--top", "top", "--emit-dir", "lg:" + mode,
        "--emit-dir", "verilog:" + mode + "_v", *flags, work="shared")
    if mode == "off":
        continue
    prove("source_" + mode, "off", mode)
    run("synth_" + mode, "synth", source, "--top", "top", *flags,
        "--set", "synth.mapper=bsyn", "--set", "synth.covers=false", "--set", "synth.clock.report=true",
        "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}", "--emit-dir", "lg:mapped_" + mode)
    prove("proof_" + mode, "off", "mapped_" + mode, "--lib", "lg:models")

gates = json.loads((root / "w_synth_keep/synth/pcrs_clock_structure.json").read_text())["gating_functions"]
assert len(gates) == 1 and gates[0]["enable"]["kind"] == "wire" and gates[0]["flop_clock_pins"] == 32, gates
prove("optional_ref", "keep", "bypass")
free = ["--set", "formal.lec.free_bypass=true"]
for ref in ("off", "keep"):
    proof = prove("free_" + ref, ref, "keep", *free)
    assert any("free_bypass:1 " in step for step in proof["recipe"]), proof
prove("free_negative", "bypass", "keep", *free, refuted=True)
empty = run("free_empty", "lec", "--impl", "lg:bypass", "--ref", "lg:off", "--top", "top", *free, expected=2)
assert "no optional implementation clock gates" in empty["error"]["message"], empty
# The reverse obligation is intentionally stronger. The plain load
# specifies a value even when the optional implementation holds instead.
prove("plain_ref", "bypass", "keep", refuted=True)
v, = (root / "keep_v").glob("*.v")
assert " : 'x" in v.read_text() and "__en_latched <=" not in v.read_text(), v.read_text()
run("verilog", "compile", v, "--reader", "slang", "--top", "top", "--emit-dir", "lg:roundtrip")
prove("verilog_keep", "roundtrip", "keep")
prove("verilog_bypass", "roundtrip", "bypass")
run("slang", "compile", v, "--reader", "slang", "--top", "top", "--set", setting + "keep",
    "--emit-dir", "lg:slang", "--emit-dir", "verilog:slang_v")
sv, = (root / "slang_v").glob("*.v")
assert " : 'x" in sv.read_text() and "clock_cell" in sv.read_text(), sv.read_text()
prove("slang_keep", "off", "slang")


# The decision follows the fill mux through factoring. A warm replay
# requested with -d must still have the cold run's decisions and spans.
def decisions(label, code):
    records = (json.loads(line) for line in (root / (label + ".jsonl")).read_text().splitlines())
    return [r for r in records if r["code"] == code]


control = root / "control.prp"
control.write_text("""pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (a:U8@[], b:U8@[], c:U8@[]) {
  reg first:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  reg second:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  reg mixed:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance {
    first = if valid_in { d } else { 0b? }
    second = if valid_in { d ^ 1 } else { 0b? }
    mixed = if valid_in { d } else { 0ub0??????? }
  }
  a = first
  b = second
  c = mixed
}
""")
for mode in ("keep", "split", "bypass", "off"):
    for repeat in (False, True):
        label = f"decisions_{mode}_{repeat}"
        debug = ["-d", "optional-clock-decision"] if repeat else []
        result = run(
            label,
            "compile",
            control,
            "--top",
            "top",
            "--set",
            setting + mode,
            "--emit-dir",
            "lg:" + label,
            "--emit",
            "diagnostics:" + label + ".jsonl",
            *debug,
            work="decisions_" + mode,
        )
        records = decisions(label, "optional-clock-decision")
        if repeat:
            # Debug builds also validate the cached LNAST on a full hit.
            cache = result["incremental"]["compile"]
            assert cache["hits"] > 0 and cache["misses"] == 0, cache
            assert result["recipe"] in ([], ["pass.lnastfmt"]), result["recipe"]
            assert [(r["span"], r["message"]) for r in records] == cold
        else:
            cold = [(r["span"], r["message"]) for r in records]
        if mode == "off":
            assert not records
            continue
        words = {r["span"]["start_line"]: r["message"] for r in records if r["span"]}
        assert set(words) == {6, 7, 8}
        assert "register=mixed bits=8 action=unmatched reason=partial-unknown" in words[8]
        groups = {"keep": 1, "split": 2, "bypass": 0}[mode]
        assert any(f"groups_created={groups}" in r["message"] and "words_unmatched=1" in r["message"] for r in records)
        ids = {words[i].split("gate=")[1] for i in (6, 7)}
        assert len(ids - {"-"}) == groups
        if mode == "bypass":
            assert all("action=bypass reason=requested" in words[i] for i in (6, 7))

for minimum, action in ((16, "keep reason=eligible"), (33, "bypass reason=below-minimum")):
    label = f"threshold_{minimum}"
    run(
        label,
        "synth",
        source,
        "--top",
        "top",
        "--set",
        setting + "keep",
        "--set",
        "synth.mapper=bsyn",
        "--set",
        "synth.covers=false",
        "--set",
        f"synth.liberty={lib}",
        "--set",
        f"synth.sdc={sdc}",
        "--set",
        f"synth.clock.gate_min_bits={minimum}",
        "--emit",
        "diagnostics:" + label + ".jsonl",
    )
    matching = [r for r in decisions(label, "optional-clock-map") if f"bits=32 minimum={minimum} action={action}" in r["message"]]
    assert matching and all(r["span"]["start_line"] == 12 and Path(r["span"]["file"]).name == source.name for r in matching)

# The validity bit clears on an empty advance, the live payload stalls,
# reset wins with advance low, and a fresh payload arrives on wake-up.
bench = """
test top.stalls_and_reset {
  mut dut = top
  tick 8 {
    dut.advance = clock != 2 and clock != 4 and clock != 6
    dut.rst = clock == 0 or clock == 6
    dut.valid_in = clock == 1 or clock == 5 or clock == 7
    dut.d = 100 + clock
    step
    if clock == 0 or clock == 6 {
      assert(!dut.valid and dut.q == 0)
    } elif clock == 1 or clock == 2 {
      assert(dut.valid and dut.q == 101)
    } elif clock == 3 or clock == 4 {
      assert(!dut.valid and dut.q == EMPTY_VALUE)
    } elif clock == 5 {
      assert(dut.valid and dut.q == 105)
    } else {
      assert(dut.valid and dut.q == 107)
    }
  }
}
"""
for mode, value in [("keep", 101), ("bypass", 103)]:
    source.write_text(fixture.read_text() + bench.replace("EMPTY_VALUE", str(value)))
    result = run("sim_" + mode, "sim", source, "--set", setting + mode)
    test, = result["tests"]
    assert test["status"] == "pass" and test["sim_cycles"] == 8, test

# Factoring advance below an explicit gate produces a chain. When the
# parent blocks a required write, dropping it during LEC would falsely
# prove variant 3. Both independent bypass inputs are free on each edge.
bank = fixture.with_name("fill_bank.prp")
run("bank", "compile", bank.resolve(), "--top", "top", "--emit-dir", "lg:bank")
bank_sdc = root / "bank.sdc"
bank_sdc.write_text(sdc.read_text().replace("advance d", "advance bypass_hi bypass_lo d"))
for variant in (1, 2, 3):
    name = f"fill_bank_{variant}"
    src = bank.with_name(name + ".prp").resolve()
    run(name, "synth", src, "--top", "top", "--set", "synth.mapper=bsyn", "--set", "synth.covers=false",
        "--set", "synth.clock.gate=true", "--set", "synth.clock.report=true",
        "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={bank_sdc}", "--emit-dir", "lg:" + name)
    report = root / ("w_" + name) / "synth/pcrs_clock_structure.json"
    functions = json.loads(report.read_text())["gating_functions"]
    assert any(g["parent"] and g["flop_clock_pins"] == 16 for g in functions), functions
    prove("proof_" + name, "bank", name, "--lib", "lg:models", refuted=variant == 3)
