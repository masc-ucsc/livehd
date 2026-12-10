#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compile and synthesis lint share graph checks and preserve fatal loop diagnostics."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

lhd = Path("lhd/lhd").resolve()
library = Path("inou/prp/tests/abc/test.lib").resolve()


def lint(root, name, rtl, expected_exit=0, *, command="compile"):
    source = root / (name + ".sv")
    source.write_text(rtl)
    work = root / f"{name}-{command}"
    options = []
    if command == "synth":
        options = ["--until", "compile", "--set", f"synth.liberty={library}", "--set", "synth.timing=false"]
    result = subprocess.run(
        [lhd, command, source, "--top", name, "--workdir", work, "--diag-fmt", "pretty", "-q", *options],
        capture_output=True, text=True, timeout=20,
    )
    assert result.returncode == expected_exit, (result.returncode, result.stdout, result.stderr)
    report = json.loads((work / "lint.json").read_text())
    assert report["schema_version"] == 1, report
    assert report["graph_checks_complete"] == (expected_exit == 0), report
    for issue in report["issues"]:
        assert issue["message"] and issue["suggestion"], issue
        assert Path(issue["file"]).name == source.name, issue
        assert issue["location"] == f'{issue["file"]}:{issue["line"]}', issue
        assert 1 <= issue["line"] <= len(rtl.splitlines()), issue
    return report["issues"]


with tempfile.TemporaryDirectory(prefix="synth-lint-", dir=os.environ.get("TEST_TMPDIR")) as temp:
    root = Path(temp)
    loop_rtl = """module mloop(input logic clk, we, input logic [3:0] wa, wd, x, output logic [3:0] o);
  logic [3:0] mem [16];
  logic [3:0] rd, addr;
  always_ff @(posedge clk) if (we) mem[wa] <= wd;
  assign rd   = mem[addr];
  assign addr = rd ^ x;
  assign o    = rd;
endmodule
"""
    loops = lint(root, "mloop", loop_rtl, expected_exit=6)
    assert loops == lint(root, "mloop", loop_rtl, expected_exit=6, command="synth"), loops
    assert len(loops) == 1 and loops[0]["code"] == "comb-loop", loops
    hops = loops[0]["loop"].split(" -> ")
    assert len(hops) >= 3 and hops[0] == hops[-1], loops

    # Three distinct reads plus a write to wide, one read plus a write to narrow.
    # The two other arrays are exactly on the two size boundaries.
    memories = lint(root, "memories", """module memories(input logic clk, we,
  input logic [11:0] a, b, c, d, input logic [63:0] v,
  output logic [63:0] p, q, r, s, output logic [62:0] t, u);
  logic [63:0] wide [513];
  logic [62:0] narrow [2049];
  logic [63:0] wide_limit [512];
  logic [62:0] narrow_limit [2048];
  always_ff @(posedge clk) if (we) begin
    wide[a[9:0]] <= v;
    narrow[a] <= v[62:0];
    wide_limit[a[8:0]] <= v;
    narrow_limit[a[10:0]] <= v[62:0];
  end
  assign p = wide[b[9:0]];
  assign q = wide[c[9:0]];
  assign r = wide[d[9:0]];
  assign s = wide_limit[b[8:0]];
  assign t = narrow[b];
  assign u = narrow_limit[b[10:0]];
endmodule
""", command="synth")
    assert {(i["entries"], i["width_bits"], i["line"]) for i in memories if i["code"] == "large-memory"} == {
        (513, 64, 4), (2049, 63, 5),
    }, memories
    assert sorted((i["code"], i["ports"]) for i in memories if "ports" in i) == [
        ("heavily-multiported-memory", 4), *[("multiported-memory", 2)] * 3,
    ], memories

    # Keep each destination as one module input. Give the two control ports
    # ordinary names, so only their clock/reset use can suppress their findings.
    rtl = """module lane(input e, f, dat, mask, output reg q);
  always @(posedge e or negedge f) if (!f) q <= 1'b0; else q <= dat & mask;
endmodule
module fanouts(input e, f, a, b, c, input [128:0] data, output [128:0] q);
  wire many = a ^ b;
  wire mid_fanout = a ^ c;
  wire boundary = b ^ c;
"""
    for i in range(129):
        mask = "mid_fanout" if i < 33 else "boundary" if i < 65 else "1'b1"
        rtl += f"  lane u{i}(e, f, many & data[{i}], {mask}, q[{i}]);\n"
    rtl += "endmodule\n"
    fanouts = lint(root, "fanouts", rtl)
    assert sorted((i["code"], i["destination_edges"]) for i in fanouts) == [
        ("high-fanout", 33), ("very-high-fanout", 129), ("very-high-fanout", 129),
    ], fanouts
    assert any(i["node"] == "data" and i["location_kind"] == "use" for i in fanouts), fanouts

    # An unchanged shared LG library can take the artifact fast path. Its other design must stay outside the lint scan.
    shared_lg = f"lg:{root / 'shared-lg'}"
    subprocess.run([lhd, "compile", root / "fanouts.sv", "--emit-dir", shared_lg, "-q"], check=True, timeout=20)
    work = root / "warm"
    result = root / "warm.json"
    fixture = library.parent.parent / "pyrope" / "abc_comb.prp"
    compile_args = [lhd, "compile", fixture, "--emit-dir", shared_lg, "--workdir", work,
                    "--result-json", result, "-q"]
    for _ in range(2):
        subprocess.run(compile_args, check=True, timeout=20)
        report = json.loads((work / "lint.json").read_text())
        assert report["graph_checks_complete"] and not report["issues"], report
    phases = json.loads(result.read_text())["phases"]
    assert any(phase["name"] == "compile.cache.lg_artifact" for phase in phases), phases
    assert not any(phase["name"] == "compile.cache.lg_lookup" for phase in phases), phases
