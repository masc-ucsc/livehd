#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove a word split before using a faster partial bypass in a routed bank."""

import json
import os
import runpy
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import CLOCK_PLACEMENT, seq_library

root = Path(os.environ["TEST_TMPDIR"])
compiler = Path("lhd/lhd").resolve()
lib, lef = seq_library(root)
tech = Path("inou/lefdef/tests/data/sky130hd.tlef").resolve()
driver = runpy.run_path("lhd/clock_fallback.py")
source = root / "banks.prp"
sdc = root / "bank.sdc"
constraints = """create_clock -name clk -period 3 [get_ports clk]
set_input_delay -clock clk 0.55 [get_ports {advance rst}]
DATA_DELAY
set_input_delay -clock clk 2.45 [get_ports valid_in]
set_output_delay -clock clk 0.1 [all_outputs]
"""
settings = [
    f"synth.liberty={lib}",
    "synth.rcx_rules=",
    "synth.backsynth.virtual_buffers=true",  # the layouts do not follow how the mapper builds trees
    f"synth.lef={tech},{lef}",
    f"synth.sdc={sdc}",
    "synth.covers=false",
    *CLOCK_PLACEMENT,
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    # The tree the fallback is judged on here: the choices that are on by default now are tested in lhd_route_defaults_smoke.
    "synth.clock.tree.bypass_buffers=false",
    "synth.clock.tree.window_split=false",
    "synth.clock.tree.fast_trunk=false",
    "synth.clock.tree.cells=",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.80",
    "synth.backsynth.replay=off",
]


def read(path):
    return json.loads(path.read_text())


def run(label, after, *args, limit=8, rtl=source):
    # Hold repair ends every arm just above its 10 ps target, so a reserve
    # near the target tells nothing apart. In the wide case the early data
    # arrival violates hold in every arm. The late one leaves the data pins
    # more setup slack than the guarded gate, so keep and word are repaired.
    # In the full bypass these pins limit setup and the repair may not delay
    # them: only that arm misses the reserve.
    wide = label in ("flat", "both")
    # On the plan grid the bypass misses the preview hold reserve by 6 ps but
    # passes it after routed repair.
    density, iterations = (10, 58) if label == "plan" else (9, 90) if wide else (8, 95)
    args = (*args, "--set", f"synth.place.grid.density={density}", "--set", f"synth.place.iterations={iterations}")
    # The Verilog sources check the reported arms, not a winner.
    arrivals = ("-min 0.45", "-max 1.6") if wide and rtl is source else ("0.532" if label == "plan" else "0.55",)
    data = "\n".join(f"set_input_delay {arrival} -clock clk [get_ports {{d0 d1}}]" for arrival in arrivals)
    sdc.write_text(constraints.replace("DATA_DELAY", data))
    if label == "plan":
        args = (*args, "--set", "synth.clock.fallback.hold_percent=0.6")
    if wide:
        args = (*args, "--set", "synth.clock.fallback.hold_percent=0.17")
    cmd = [
        compiler,
        "synth",
        "clock-fallback",
        rtl,
        "--top",
        "top",
        "--workdir",
        root / label,
        "--set", f"synth.clock.fallback.pass_limit={limit}",
        *args,
    ]
    for setting in settings + [f"synth.clock.tree.after_gr={after}"]:
        cmd.extend(["--set", setting])
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True, check=False)
    assert proc.returncode == 0, proc.stderr
    folder = Path(proc.stdout.strip()).parent
    report = read(folder / "selection.json")
    optional = rtl.suffix == ".prp" or any(flag in args for flag in ("synth.clock.fallback.optional_gates=true", "synth.clock.fallback.split_optional=true", "synth.clock.fallback.split_bits=true"))
    assert report["try_optional"] == optional
    for graph in (("models", "ref_off", "ref_keep") if optional else ("models", "ref_off")):
        assert report["proof_graphs"][graph] == driver["artifact_hashes"](folder / graph)
    for name, sha in report["choice_proofs"].items():
        assert driver["digest"](folder / name) == sha
    assert report["pass_budget"]["charged"] == len(report.get("previews", [])) + len(report["trials"]) <= limit
    assert (root / label / "clock_fallback/selected").resolve() == folder / report["selected"]
    trials = {t["mode"]: t for t in report["trials"]}
    for trial in report.get("previews", []) + report["trials"]:
        state = trial["mapped_state"]
        for bit in trial["clock_drivers"]:
            cell = state[bit]
            assert cell["kind"] == "flop" and cell["inputs"][bit + ":D"]["driver"]
            assert cell["clock_pin"] == bit + ":CLK"
            donor = cell["mapped_control"]
            if donor:
                gate = state[donor.rpartition(":")[0]]
                assert gate["kind"] == "gate" and gate["inputs"][donor]["driver"]
                assert any(bit in trial["gate_members"][pin] for pin, origin in trial["control_origin"].items() if origin == donor)
            else:
                assert trial["mode"] == "ungated"
    for mode, trial in trials.items():
        proof = read(folder / mode / "proof.json")
        driver["full_proof"](proof)
        assert "trusted:0" in proof["recipe"][-1] and trial["proof"] == "proven-full"
    return folder, report, trials


def check_loads(folder, trial, *, single=True):
    audit = read(folder / "route/clock_audit.json")
    (design,) = read(folder / "timing.json")["designs"]
    clocks = trial["clock_drivers"]
    gates = trial["gate_members"]
    nets = driver["routed_nets"](folder, {b: b + ":CLK" for b in clocks}, clocks, audit)
    assert set(driver["control_loads"](nets, design, clocks, gates, "advance")) == gates.keys()
    guarded = driver["control_loads"](nets, design, clocks, gates, "valid_in")
    if single:
        assert len(guarded) == 1
    assert {bit for pin in guarded for bit in gates[pin]} == clocks.keys() - set(trial["bypass_bits"])


sv = """module top(input advance, clk, input [15:0] d0, d1, input rst, valid_in,
           output logic [15:0] q0, q1);
  logic [15:0] payload0, payload1;
  always_ff @(posedge clk) begin
    if (rst) begin
      payload0 <= '0;
      payload1 <= '0;
    end else if (advance) begin
      payload0 <= valid_in ? d0 : 'x;
      payload1 <= valid_in ? d1 : 'x;
    end
  end
  assign q0 = payload0;
  assign q1 = payload1;
endmodule
"""


def check_slang():
    rtl = root / "banks.sv"
    rtl.write_text(sv)
    folder, report, trials = run("flat", "false", "--set", "synth.dr.spef=winner.spef", "--set", "synth.clock.fallback.split_optional=true", "--set", "synth.clock.fallback.split_bits=true", rtl=rtl)
    assert report["reader"] == "slang" and report["optional"]
    assert set(trials) == {"keep", "word", "bits", "bypass", "ungated"}
    for mode, label, count in (("keep", "choices", 1), ("split", "split_choices", 2), ("bits", "bits_choices", 32)):
        proof = read(folder / (label + ".json"))
        driver["full_proof"](proof)
        assert any(f"free_bypass:{count} " in step for step in proof["recipe"])
        assert report["proof_graphs"]["ref_" + mode] == driver["artifact_hashes"](folder / ("ref_" + mode))
        argv = read(folder / (mode + ".argv.json"))
        assert argv[argv.index("--reader") + 1] == "slang" and report["source"] in argv
    for mode, trial in trials.items():
        assert trial["rcx_identity"].startswith("rcx:detailed_route_rcx:")
        assert "lg:../ref_off" in read(folder / mode / "proof.argv.json")
    # Even the bypassed lanes must keep advance. Trace valid_in separately.
    for mode, count in (("word", 16), ("bits", 8)):
        assert len(trials[mode]["bypass_bits"]) == count
        check_loads(folder / mode, trials[mode], single=False)


def check_verilog():
    rtl = root / "banks.v"
    rtl.write_text(sv.replace("always_ff", "always").replace("output logic", "output wire")
                   .replace("logic", "reg").replace("'x", "16'hxxxx").replace("'0", "16'h0"))
    # Switch the search on and off in one workdir. A proof against a
    # coupled gate cannot leak into the required-only default.
    for enabled in (False, True, False):
        options = ["--set", "synth.clock.fallback.optional_gates=true"] if enabled else []
        folder, report, trials = run("flat", "false", "--set", "synth.dr.spef=winner.spef", *options, rtl=rtl)
        assert report["reader"] == "slang" and report["try_optional"] == report["optional"] == enabled
        if enabled:
            assert set(trials) == {"keep", "bypass", "ungated"}
            proof = read(folder / "choices.json")
            driver["full_proof"](proof)
            assert any("free_bypass:1 " in step for step in proof["recipe"])
            assert set(report["choice_proofs"]) == {"choices.json"}
            assert trials["bypass"]["gate_members"] and not trials["ungated"]["gate_members"]
        else:
            assert not report["choice_proofs"] and set(report["proof_graphs"]) == {"models", "ref_off"}
            assert "bypass" not in trials
            assert not any("optional_gates=" in arg for arg in read(folder / "keep/synth.argv.json"))


flat = """pub mod top(advance:Bool, clk:Clock, d0:U16, d1:U16, rst:Reset, valid_in:Bool) -> (q0:U16@[], q1:U16@[]) {
  reg payload0:U16:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  reg payload1:U16:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance {
    payload0 = if valid_in { d0 } else { 0b? }
    payload1 = if valid_in { d1 } else { 0b? }
  }
  q0 = payload0
  q1 = payload1
}
"""
banks = """pub mod bank(advance:Bool, clk:Clock, d:U12, rst:Reset, valid_in:Bool) -> (q:U12@[]) {
  reg payload:U12:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance { payload = if valid_in { d } else { 0b? } }
  q = payload
}
pub mod top(advance:Bool, clk:Clock, d0:U12, d1:U12, rst:Reset, valid_in:Bool) -> (q0:U12@[], q1:U12@[]) {
  const left = bank(advance=advance, clk=clk, d=d0, rst=rst, valid_in=valid_in)
  const right = bank(advance=advance, clk=clk, d=d1, rst=rst, valid_in=valid_in)
  q0 = left.q
  q1 = right.q
}
"""


def check_words():
    source.write_text(flat)
    _, original, baseline = run("flat", "false")
    assert "word" not in baseline and original["selected"] == "keep"
    for warm in (False, True):
        folder, report, trials = run("flat", "false", "--set", "synth.clock.fallback.split_optional=true")
        assert report["selected"] == "word" and report["far_word"]["proof"] == "proven-full"
        assert report["proof_graphs"]["ref_split"] == driver["artifact_hashes"](folder / "ref_split")
        assert {"choices.json", "split_choices.json"} <= report["choice_proofs"].keys()
        for label, count in (("choices", 1), ("split_choices", 2)):
            proof = read(folder / (label + ".json"))
            driver["full_proof"](proof)
            assert any(f"free_bypass:{count} " in step for step in proof["recipe"])
        word = trials["word"]
        assert word["physical_hit"] == warm and trials["keep"]["physical_hit"]
        assert trials["bypass"]["reject"] == ["hold"] and trials["ungated"]["reject"] == ["arrival"]
        assert word["setup_ps"] > trials["keep"]["setup_ps"] and word["hold_ps"] >= word["hold_reserve_ps"]
        name = report["far_word"]["register"]
        assert set(word["bypass_bits"]) == {f"{name}[{bit}]" for bit in range(16)}
        check_loads(folder / "word", word)


def check_preview():
    # A preview can select the same edit. The routed choice still needs a proof.
    source.write_text(flat.replace("U16", "U12"))
    for limit in (6, 7):
        folder, report, trials = run("plan", "true", "--set", "synth.clock.fallback.split_optional=true", "--set", "synth.clock.fallback.plan_first=true", limit=limit)
        previews = {t["mode"]: t for t in report["previews"]}
        assert trials["word"]["bypass_bits"] == previews["word"]["bypass_bits"]
        check_loads(folder / "word", trials["word"])
        # A faster bypass missed hold in the preview. Routing repairs it if
        # one more pass is available. Otherwise keep the verified split.
        assert previews["bypass"]["risks"] == ["hold"] and report["hold_challenger"] == "bypass"
        assert report["pass_budget"]["charged"] == limit
        if limit == 6:
            assert report["selected"] == "word" and "bypass" not in trials
            assert report["pass_budget"]["skipped"] == [{"mode": "bypass", "preview": False, "passes": 1}]
        else:
            assert report["selected"] == "bypass" and trials["bypass"]["hold_ps"] >= trials["bypass"]["hold_reserve_ps"]
            assert trials["bypass"]["setup_ps"] > trials["word"]["setup_ps"]
            assert trials["word"]["physical_hit"] and not trials["bypass"]["physical_hit"]


def check_subset(label, size):
    # Each scalar needs a free choice even after proving a shared guard.
    folder, report, trials = run(label, "false", "--set", "synth.clock.fallback.split_bits=true")
    proof = read(folder / "bits_choices.json")
    assert report["proof_graphs"]["ref_bits"] == driver["artifact_hashes"](folder / "ref_bits")
    assert {"choices.json", "bits_choices.json"} <= report["choice_proofs"].keys()
    driver["full_proof"](proof)
    assert any(f"free_bypass:{size * 2} " in step for step in proof["recipe"])
    assert report["far_bits"]["proof"] == "proven-full"
    lanes = trials["bits"]
    assert len(lanes["bypass_bits"]) == size // 2
    assert set(lanes["bypass_bits"]) < {f"{report['far_bits']['register']}[{i}]" for i in range(size)}
    check_loads(folder / "bits", lanes, single=False)


def check_banks():
    # Two calls can have separate logical gates even with the same actuals.
    # Bypass the limiting occurrence and keep the other child gated.
    source.write_text(banks)
    folder, report, trials = run("pair", "false", "--set", "synth.clock.fallback.split_optional=true")
    assert "word" not in trials and len(trials["local"]["bypass_bits"]) == 12
    check_loads(folder / "local", trials["local"])

    check_subset("pair", 12)


def check_bits():
    source.write_text(flat)
    check_subset("flat", 16)

    # Giving PCRS more room to balance the siblings can let a half word
    # outperform the word. Recheck every alternative under the same bound.
    folder, report, trials = run("both", "false", "--set", "synth.clock.fallback.split_optional=true", "--set", "synth.clock.fallback.split_bits=true",
                                 "--set", "synth.clock.tree.skew_period_fraction=0.065")
    assert report["selected"] == "bits"
    assert trials["bits"]["setup_ps"] > trials["word"]["setup_ps"] > trials["keep"]["setup_ps"]
    assert trials["bits"]["hold_ps"] >= trials["bits"]["hold_reserve_ps"]
    assert trials["bypass"]["reject"] == ["hold"] and trials["ungated"]["reject"] == ["arrival"]
    check_loads(folder / "bits", trials["bits"], single=False)

    # Do not accept a name-based request to splice a coupled clock, an
    # invalid lane or a repeated entry. No proof from the previous run applies.
    cmd = read(folder / "bits/synth.argv.json")
    idx = next(i for i, arg in enumerate(cmd) if arg.startswith("synth.clock.bypass_bits="))
    for mode, names in (("split", "payload0[1]"), ("bits", "payload1[16]"), ("bits", "payload0[0],payload0[0]")):
        args = [arg.replace("optional_gates=bits", "optional_gates=" + mode) for arg in cmd]
        args[idx] = "synth.clock.bypass_bits=" + names
        args[args.index("--workdir") + 1] = str(root / "invalid")
        args[args.index("--result-json") + 1] = str(root / "invalid.json")
        proc = subprocess.run(args, cwd=root, capture_output=True, text=True, check=False)
        assert proc.returncode and "distinct independently gated bits" in read(root / "invalid.json")["error"]["message"]


if __name__ == "__main__":
    checks = {"words": check_words, "preview": check_preview, "banks": check_banks, "bits": check_bits,
              "slang": check_slang, "verilog": check_verilog}
    for case in sys.argv[1:] or checks:
        checks[case]()
