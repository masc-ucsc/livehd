# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove stitched two- and three-color graphs after editing one color at a time."""

import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
work = root / "work"
rtl = root / "fold.prp"
sdc = root / "fold.sdc"
lib = root / "cells.lib"
sdc.write_text("""create_clock -name v -period 30
set_input_delay -clock v 0 [all_inputs]
set_output_delay -clock v 0 [all_outputs]
""")

# Fold the two NANDs, then fold the result with an XOR in a third color.
# Use the existing table template and a symmetric delay on all inputs.
base = Path("inou/prp/tests/abc/timing.lib").read_text()
arc = """timing() { related_pin : "PIN";
 cell_rise(delay_3x3) { values("8, 9, 10", "9, 10, 11", "10, 11, 12"); }
 cell_fall(delay_3x3) { values("8, 9, 10", "9, 10, 11", "10, 11, 12"); }
 rise_transition(delay_3x3) { values("5, 6, 7", "6, 7, 8", "7, 8, 9"); }
 fall_transition(delay_3x3) { values("5, 6, 7", "6, 7, 8", "7, 8, 9"); }
}
"""
lib.write_text(base[:base.rindex("}")] + """cell(AO21B) {
 area : 3;
 pin(A) { direction : input; capacitance : 1; }
 pin(B) { direction : input; capacitance : 1; }
 pin(C) { direction : input; capacitance : 1; }
 pin(Y) { direction : output; function : "(A B) + C'";
""" + "".join(arc.replace("PIN", pin) for pin in "ABC") + "}\n}\n" + """cell(AO21BX) {
 area : 4;
 pin(A) { direction : input; capacitance : 1; }
 pin(B) { direction : input; capacitance : 1; }
 pin(C) { direction : input; capacitance : 1; }
 pin(D) { direction : input; capacitance : 1; }
 pin(Y) { direction : output; function : "((A B + C') ^ D)";
""" + "".join(arc.replace("PIN", pin) for pin in "ABCD") + "}\n}\n}\n")


def run(*args):
    result = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert result.returncode == 0, (args, result.stdout[-1200:], result.stderr[-1200:])


def synth(label, expression, replay=None, consumer="~(t & c)", third=None, *, incremental=True):
    ports = ",d:U1" if third else ""
    intermediate = "\n  mut u:U1 = 0" if third else ""
    result = f"u = {consumer}\n  }}\n  {{::[color=3]\n    y = {third}" if third else f"y = {consumer}"
    rtl.write_text(f"""mod fold(a:U1,b:U1,c:U1{ports})->(y:U1@[0]) {{
  mut t:U1 = 0{intermediate}
  {{::[color=1]
    t = {expression}
  }}
  {{::[color=2]
    {result}
  }}
}}
""")
    report = root / f"{label}.json"
    run("synth", rtl, "--top", "fold", "--workdir", work, "--stats", "--result-json", report,
        "--set", "synth.mapper=bsyn", "--set", "synth.backsynth.seed=native", "--set", "synth.covers=false",
        "--set", "synth.backsynth.virtual_buffers=true",
        "--set", "synth.flat_sweep=false", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
        "--set", "synth.fanout.audit=true",
        *(("--set", f"synth.backsynth.replay={replay}") if replay is not None else ()),
        *(("--set", "lhd.incremental=false") if not incremental else ()),
        "--emit-dir", f"verilog:{root / label}")
    run("lec", "--impl", f"lg:{work}/synth/net", "--ref", f"lg:{work}/synth/lg", "--lib", f"lg:{root}/models",
        "--top", "fold.fold", "--set", "formal.effort=proof", "--workdir", root / f"proof-{label}",
        "--result-json", root / "lec.json")
    lec = json.loads((root / "lec.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec
    return json.loads(report.read_text())["qor"]["bsyn"]


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/models", "--workdir", root / "lib")
cold = synth("cold", "~(a & b)")
assert cold["budget_reason"] == "no_edits" and cold["replayed"] == 0, cold
assert cold["crossed"] == cold["stored"] == 1 and cold["selected"]["wns_ps"] > cold["seed"]["wns_ps"], cold
record, = (work / "bsyn_cache/backsynth").glob("*.edits")
assert all(f'write "fold.fold__c{i}"' in record.read_text() for i in (1, 2))
warm = synth("warm", "~(a & b)", "only")
assert warm["replayed"] == 1 and warm["trials"] == 0 and warm["selected"] == cold["selected"], warm
for path in (root / "cold").glob("*.v"):
    assert path.read_bytes() == (root / "warm" / path.name).read_bytes()

adaptive = synth("adaptive", "~(a & b)", "adaptive")
assert adaptive["replayed"] == 1 and adaptive["budget_reason"] == "stable", adaptive
# The warm run also includes publication, which is still pending when the budget is set.
spent = warm["calls"] - 1
assert adaptive["calls"] <= adaptive["call_limit"] == spent + (cold["call_limit"] - spent) // 4, adaptive

# A populated incremental workdir needs no replay flag. Both opt-outs must
# honor a cold search even with a matching journal on disk.
automatic = synth("automatic", "~(a & b)")
assert automatic == adaptive, (automatic, adaptive)
disabled = synth("disabled", "~(a & b)", incremental=False)
assert disabled["stored"] == disabled["replayed"] == 0 and disabled["budget_reason"] == "configured", disabled
fresh = synth("fresh", "~(a & b)", "off")
assert fresh["replayed"] == 0 and fresh["stored"] == 1 and fresh["budget_reason"] == "configured", fresh

# Exercise both directions. B's generated IO names change when A changes.
for changed_id in (1, 2):
    if changed_id == 2:
        restored = synth("original", "~(a & b)", "only")
        assert restored["replayed"] == 1, restored
    label = f"changed{changed_id}"
    changed = synth(label, "a ^ b", "only") if changed_id == 1 else synth(label, "~(a & b)", "only", "t ^ c")
    assert changed["skipped"] == 1 and changed["replayed"] == changed["crossed"] == 0, changed
    rows = json.loads((work / "synth/qor.json").read_text())["regions"]
    hits = {row["module"]: row["cache"] for row in rows}
    neighbor = f"fold.fold__c{3 - changed_id}"
    assert hits[f"fold.fold__c{changed_id}"] == "miss" and hits[neighbor] == "hit", hits
    original = (root / label / f"{neighbor}.v").read_text()
    assert "bsx_" not in original and "NAND2" in original, original


# A→B replaces the second NAND. B→C then uses the newly created AO21B
# and its extra input. Restore before each single-color edit so the cache
# comparison measures just that change. synth() proves every stitched graph.
work = root / "chain"
chain = ("~(a & b)", "~(t & c)", "u ^ d")
cold = synth("abc", chain[0], "off", *chain[1:])
assert cold["crossed"] == cold["stored"] == 2 and cold["boundary"]["ports"] == 6, cold
assert cold["selected"]["wns_ps"] > cold["seed"]["wns_ps"], cold
for i, replacement in enumerate(("a ^ b", "t ^ c", "~(u | d)")):
    restored = synth(f"restore{i}", chain[0], "only", *chain[1:])
    assert restored["replayed"] == 2 and restored["selected"] == cold["selected"], restored
    for path in (root / "abc").glob("*.v"):
        assert path.read_bytes() == (root / f"restore{i}" / path.name).read_bytes()
    expressions = list(chain)
    expressions[i] = replacement
    changed = synth(f"edit{i}", expressions[0], "only", *expressions[1:])
    # The B→C edit uses the gate of the A→B edit, so a change of A or B stops both. A change of C leaves A, B and the order
    # of their ports as they were, and the A→B edit runs again.
    again = 1 if i == 2 else 0
    assert changed["replayed"] == changed["crossed"] == again and changed["skipped"] == 2 - again and changed["trials"] == 0, changed
    rows = json.loads((work / "synth/qor.json").read_text())["regions"]
    hits = {row["module"]: row["cache"] for row in rows}
    assert hits[f"fold.fold__c{i+1}"] == "miss", hits
    for neighbor in ((2,), (1,), (1, 2))[i]:
        assert hits[f"fold.fold__c{neighbor}"] == "hit", hits
    crossed = {path.stem for path in (root / f"edit{i}").glob("*.v") if "bsx_" in path.read_text()}
    assert crossed == ({"fold.fold", "fold.fold__c1", "fold.fold__c2"} if again else set()), crossed
