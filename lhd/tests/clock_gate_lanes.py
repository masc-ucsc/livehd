#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check physical gate membership and prove the mapped register transitions."""

import json
import os
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
lhd = Path("lhd/lhd").resolve()
lib = Path("tech/lhdfake2n/sized/cells.lib").resolve()
fixture = Path("lhd/tests/clock_gate_lanes.sv").resolve()


def run(tag, *args, expected=0):
    report = root / f"{tag}.json"
    cmd = [lhd, *args, "--workdir", root / tag, "--result-json", report]
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True, check=False)
    assert proc.returncode == expected, (cmd, proc.stderr[-1500:], proc.stdout[-1200:])
    return json.loads(report.read_text())


def prove(tag, *options, expected=0, reference=None):
    return run(
        "proof_" + tag,
        "lec",
        "--impl",
        f"lg:{root}/{tag}_net",
        "--ref",
        f"lg:{root}/{reference or tag}/synth/lg",
        "--top",
        "top",
        "--lib",
        models,
        "--set",
        "formal.effort=proof",
        *options,
        expected=expected,
    )["lec"]


def synth(tag, path, *options):
    net = f"lg:{root}/{tag}_net"
    run(
        tag,
        "synth",
        path,
        "--top",
        "top",
        "--set",
        f"synth.liberty={lib}",
        "--set",
        "synth.timing=false",
        "--set",
        "synth.clock.report=true",
        "--emit-dir",
        net,
        "--emit",
        f"verilog:{root}/{tag}.v",
        *options,
    )
    work = root / tag / "synth"
    proof = prove(tag)
    assert proof["verdict"] == "proven-full" and not proof["bounded"], (tag, proof)
    assert not proof["trusted_definitions"] and not proof["ignored_memories"], proof
    report = json.loads((work / "pcrs_clock_structure.json").read_text())
    gates = []
    for group in report["gating_functions"]:
        terms = {term["pin"] for term in group["enable_terms"]}
        for pins in group["flop_pins_by_gate"].values():
            gates.append((terms, {p.split(".")[-1].split(":")[0] for p in pins}))
    return gates


def bits(name, first, end):
    return {f"{name}[{i}]" for i in range(first, end)}


models = f"lg:{root}/models"
run("cells", "pass", "liberty", "gensim", lib, "--emit-dir", models)
for mapper in ("bsyn", "abc"):
    groups = synth(mapper, fixture, "--set", "synth.mapper=" + mapper)
    assert len(groups) == 7, groups
    named = bits("myreg", 6, 9) | bits("reverse_q", 6, 9)
    assert ({"en"}, bits("bar", 0, 8) | bits("shared_q", 0, 8) | named) in groups, (
        groups
    )
    assert (
        {"a"},
        bits("mixed", 1, 8) | bits("masked", 0, 8) | bits("split", 12, 16),
    ) in groups, groups
    assert ({"b"}, bits("split", 8, 12)) in groups, groups
    assert ({"load", "a"}, bits("nested", 4, 8)) in groups, groups
    assert ({"load"}, bits("nested", 0, 4)) in groups, groups
    for start in (0, 4):
        assert any(sinks == bits("cleared", start, start + 4) for _, sinks in groups), (
            groups
        )
    emitted = (root / f"{mapper}.v").read_text()
    assert all(f"\\{name} (" in emitted for name in named), emitted

assert synth("pyrope", fixture.with_suffix(".prp")) == [({"en"}, bits("q", 1, 8))]

# Four scalar writes with equivalent but differently decoded conditions.
# The two active-low pairs can share a gate even though only one has an explicit enable.
small = root / "small.sv"
small.write_text("""module top(input clk, en, a, b, c, input [10:0] d,
                         output reg p, q, r, s, alone, output reg [3:0] mixed, output reg [1:0] lower);
  always_ff @(posedge clk) begin
    if (en) p <= d[0];
    if ((en&a) | (en&b) | (en&~a&~b)) q <= d[1];
    if ((en|b) & (en|a) & (en|~a|~b)) r <= d[2];
    if ((en&~c) | (en&a) | (en&c&~a)) s <= d[3];
    mixed[1:0] <= a ? mixed[1:0] : d[5:4];
    mixed[3:2] <= d[7:6];
    if (!a) lower <= d[9:8];
    if (b) alone <= d[10];
  end
endmodule
""")
groups = synth("small", small)
assert len(groups) == 2 and ({"en"}, {"p", "q", "r", "s"}) in groups, groups
assert any(sinks == bits("lower", 0, 2) | bits("mixed", 0, 2) for _, sinks in groups), (
    groups
)
assert not synth("threshold", small, "--set", "synth.clock.gate_min_bits=5")

# Keep the unselected low lane, the clipped high bits, shifts and permutations off the gate.
groups = synth("paths", fixture.with_name("clock_gate_paths.sv"))
assert len(groups) == 3, groups
assert ({"a"}, bits("clipped", 0, 6)) in groups, groups
assert ({"en"}, bits("part", 1, 8)) in groups, groups
assert any(sinks == bits("nested", 4, 8) for _, sinks in groups), groups

# A declaration-only edit must invalidate cached names. A parent-clock trial
# consumes those same external names while the proof uses zero-based lanes.
word = root / "word.sv"
for left, right in ((15, 8), (18, 25)):
    word.write_text(f"""module top(input clk, en, input [7:0] d, output reg [{left}:{right}] word);
  always_ff @(posedge clk) if (en) word <= d;
endmodule
""")
    indices = bits("word", min(left, right), max(left, right) + 1)
    assert synth("range", word) == [({"en"}, indices)]
assert synth("restore", word, "--set", "synth.clock.parent_bits=word[24]") == [
    ({"en"}, indices - {"word[24]"})
]
imported = f"lg:{root}/imported"
run(
    "read",
    "compile",
    word,
    "--reader",
    "yosys-verilog",
    "--top",
    "top",
    "--emit-dir",
    imported,
)
assert synth("imported_word", imported) == [({"en"}, indices)]

# A small word can have a ten-digit source bound. Two independent processes
# give the Yosys reader two chunks, while Slang sees one packed register.
word.write_text("""module top(input clk, a, b, input [7:0] d,
                        output reg [1000000000:1000000007] word);
  always_ff @(posedge clk) if (a) word[1000000000:1000000003] <= d[7:4];
  always_ff @(posedge clk) if (b) word[1000000004:1000000007] <= d[3:0];
endmodule
""")
upper = bits("word", 1000000000, 1000000004)
lower = bits("word", 1000000004, 1000000008)
groups = synth("chunks", word)
assert len(groups) == 2 and ({"a"}, upper) in groups and ({"b"}, lower) in groups, (
    groups
)
chunks = f"lg:{root}/chunks_import"
run(
    "read_chunks",
    "compile",
    word,
    "--reader",
    "yosys-verilog",
    "--top",
    "top",
    "--emit-dir",
    chunks,
)
groups = synth("chunks_mapped", chunks)
assert len(groups) == 2 and ({"a"}, upper) in groups and ({"b"}, lower) in groups, (
    groups
)
proof = prove("chunks_mapped", reference="chunks")
assert proof["verdict"] == "proven-full" and not proof["bounded"], proof

word.write_text("""module top(input clk, en, input [7:0] d,
                        output reg [1000000007:1000000000] word);
  always_ff @(posedge clk) if (en) word <= d;
endmodule
""")
assert synth(
    "high_restore", word, "--set", "synth.clock.parent_bits=word[1000000001]"
) == [({"en"}, (upper | lower) - {"word[1000000001]"})]

# The encoder still compares the low bits without Q readers. Their clock
# guard must match the observed lanes. The constant-D register can disappear.
word.write_text("""module top(input clk, en, input [7:0] d, output [5:0] hi, output reg [7:0] fill);
  reg [15:8] word;
  assign hi = word[15:10];
  always_ff @(posedge clk) begin
    if (en) word <= d;
    fill <= en ? 8'h5a : fill;
  end
endmodule
""")
groups = synth("partial", word)
assert len(groups) == 1 and bits("word", 10, 16) <= groups[0][1], groups

# The choice of a constant power-on value requires the reference to allow it.
strict = prove("partial", "--set", "formal.gold_x=zero", expected=10)
assert strict["verdict"] == "refuted-cex", strict
