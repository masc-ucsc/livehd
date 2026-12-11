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


def lint(root, name, rtl, expected_exit=0, *, command="compile", sets=(), tag=""):
    source = root / (name + ".sv")
    source.write_text(rtl)
    work = root / f"{name}-{command}{tag}"
    options = [arg for key in sets for arg in ("--set", key)]
    if command == "synth":
        options += ["--until", "compile", "--set", f"synth.liberty={library}", "--set", "synth.timing=false"]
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
    # Each check has a synth.lint.<check>.enable switch; the loop still fails the compile.
    assert lint(root, "mloop", loop_rtl, expected_exit=6, sets=["synth.lint.combloop.enable=false"], tag="-off") == []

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
    # The thresholds are synth.lint.<check>.<knob> options.
    memories_rtl = (root / "memories.sv").read_text()
    tuned = lint(root, "memories", memories_rtl, command="synth", tag="-tuned", sets=[
        "synth.lint.memsize.wide_bits=65", "synth.lint.multiport.ports=2", "synth.lint.multiport.heavy_ports=4"])
    assert sorted((i["code"], i.get("entries"), i.get("ports")) for i in tuned) == [
        ("large-memory", 2049, None), ("multiported-memory", 513, 4)], tuned
    assert lint(root, "memories", memories_rtl, command="synth", tag="-off", sets=[
        "synth.lint.memsize.enable=false", "synth.lint.multiport.enable=false"]) == []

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
    tuned = lint(root, "fanouts", rtl, tag="-tuned", sets=["synth.lint.fanout.edges=64", "synth.lint.fanout.very_high_edges=200"])
    assert sorted((i["code"], i["destination_edges"]) for i in tuned) == [("high-fanout", 129)] * 2, tuned
    assert lint(root, "fanouts", rtl, tag="-off", sets=["synth.lint.fanout.enable=false"]) == []
    for bad in ("synth.lint.fanout.edges=lots", "synth.lint.fanout.enable=maybe", "synth.lint.nosuch.enable=true"):
        result = subprocess.run([lhd, "compile", root / "fanouts.sv", "--set", bad, "-q"], capture_output=True, text=True, timeout=20)
        assert result.returncode != 0 and "synth.lint" in result.stderr + result.stdout, (bad, result)

    # Reset identity crosses module boundaries per module. `pre` and `unit` both take
    # their reset at the same port position, so one module's reset must not hide the
    # other's (pin identity is local to a graph). `grp` takes its reset last, so only
    # the per-module carry from `unit` can mark it.
    rtl = """module pre(input clk, input reset, input d, output reg q);
  always @(posedge clk) if (reset) q <= 1'b0; else q <= d;
endmodule
module unit(input clk, input reset, input en, input d, output reg q);
  always @(posedge clk) if (reset) q <= 1'b0; else if (en) q <= d;
endmodule
module grp(input clk, input [39:0] d, input [39:0] en, output [39:0] q, input reset);
"""
    for i in range(40):
        rtl += f"  unit u{i}(clk, reset, en[{i}], d[{i}], q[{i}]);\n"
    rtl += """endmodule
module hier_reset(input clk, input reset, input [39:0] d, input [39:0] en, output p, output [39:0] q);
  pre p0(clk, reset, d[0], p);
  grp g0(clk, d, en, q, reset);
endmodule
"""
    hier = lint(root, "hier_reset", rtl)
    assert not any(i.get("node") == "reset" for i in hier), hier
    assert {i["node"] for i in hier if "destination_edges" in i} == {"d", "en"}, hier

    # A register-array reset writes every entry through its own memory write port, so
    # the reset drives one enable per entry and still is no fanout finding.
    array_reset = lint(root, "array_reset", """module array_reset(input logic clk, rst, we,
  input logic [5:0] ra, wa, input logic [7:0] wd, output logic [7:0] rd);
  logic [7:0] regs [40];
  assign rd = regs[ra];
  always_ff @(posedge clk) begin
    if (rst) begin for (int i = 0; i < 40; i++) regs[i] <= 8'h0; end
    else if (we) regs[wa] <= wd;
  end
endmodule
""")
    assert not any("destination_edges" in i for i in array_reset), array_reset
    # 40x8 = 320 bits is within synth.lint.multiport.bits (1024): too small to be a multiport finding.
    assert not any("ports" in i for i in array_reset), array_reset
    # The per-entry reset writes are no ports: one write and one read remain.
    array_reset = lint(root, "array_reset", (root / "array_reset.sv").read_text(), sets=["synth.lint.multiport.bits=319"], tag="-small")
    assert [(i["code"], i["ports"], i["entries"], i["width_bits"]) for i in array_reset if "ports" in i] == [
        ("multiported-memory", 2, 40, 8)], array_reset
    assert lint(root, "array_reset", (root / "array_reset.sv").read_text(), sets=["synth.lint.multiport.bits=320"], tag="-limit") == []

    # A reset value on more than 8K bits of a 1-2 port memory with a multi-bit read
    # forces flops/latches instead of an SRAM. Exactly 8K bits, no reset, three ports,
    # or a single-bit entry is no such finding.
    def memory(name, entries, width, *, reset=True, sensitivity="", reads=1, sets=(), tag=""):
        index = (entries - 1).bit_length()
        rtl = f"module {name}(input logic clk, rst, we, input logic [{index - 1}:0] wa"
        rtl += "".join(f", ra{r}" for r in range(reads))
        rtl += f", input logic [{width - 1}:0] wd, output logic [{width - 1}:0] "
        rtl += ", ".join(f"rd{r}" for r in range(reads)) + ");\n"
        rtl += f"  logic [{width - 1}:0] mem [{entries}];\n"
        rtl += "".join(f"  assign rd{r} = mem[ra{r}];\n" for r in range(reads))
        rtl += f"  always_ff @(posedge clk{sensitivity}) begin\n    "
        if reset:
            rtl += f"if (rst) begin for (int i = 0; i < {entries}; i++) mem[i] <= '0; end else "
        rtl += "if (we) mem[wa] <= wd;\n  end\nendmodule\n"
        return [i for i in lint(root, name, rtl, sets=sets, tag=tag) if i["code"] == "large-memory-reset"]

    for name, sensitivity in (("reset_sync", ""), ("reset_async", " or posedge rst")):
        found = memory(name, 256, 64, sensitivity=sensitivity)
        # The sync reset writes each entry; the async one is the memory's reset pin.
        assert [(i["entries"], i["width_bits"], i["ports"]) for i in found] == [(256, 64, 2)], found
    assert memory("reset_8k", 128, 64) == []
    assert memory("reset_none", 256, 64, reset=False) == []
    assert memory("reset_3port", 256, 64, reads=2) == []
    assert memory("reset_1bit", 2048, 1) == []  # 2K bits as well: the 1-bit rule is checked by the width
    found = memory("reset_8k", 128, 64, sets=["synth.lint.memreset.bits=4096"], tag="-4k")
    assert [(i["entries"], i["width_bits"]) for i in found] == [(128, 64)], found
    found = memory("reset_3port", 256, 64, reads=2, sets=["synth.lint.memreset.max_ports=3"], tag="-3")
    assert [i["ports"] for i in found] == [3], found
    found = memory("reset_1bit", 2048, 1, sets=["synth.lint.memreset.width=0", "synth.lint.memreset.bits=1024"], tag="-w0")
    assert [(i["entries"], i["width_bits"]) for i in found] == [(2048, 1)], found
    assert memory("reset_sync", 256, 64, sets=["synth.lint.memreset.enable=false"], tag="-off") == []

    # A synchronous reset folds into each register's din/enable logic (`din = d & !reset`,
    # `en = t | reset`) and never reaches reset_pin. A reset-named port and its inversion are
    # control nets; the token test keeps an ordinary 1-bit `first` a fanout finding.
    rtl = "module sync_reset(input clk, input reset, input first, input [39:0] t, output reg [39:0] q);\n"
    rtl += "  always @(posedge clk) begin\n"
    for i in range(40):
        rtl += f"    if (reset) q[{i}] <= 1'b0; else if (t[{i}] | first) q[{i}] <= 1'b1;\n"
    rtl += "  end\nendmodule\n"
    folded = {i["node"] for i in lint(root, "sync_reset", rtl) if "destination_edges" in i}
    assert "first" in folded and not any(n == "reset" or n.startswith("eq_") or n.startswith("not_") for n in folded), folded

    # A run whose lint.json has issues ends with a warning that names the file; -q and a clean report print none.
    def stderr_of(source, top, work, *extra):
        return subprocess.run([lhd, "compile", source, "--top", top, "--workdir", work, *extra],
                              check=True, capture_output=True, text=True, timeout=20).stderr

    work = root / "warned"
    warning = f"warning: {work / 'lint.json'} has some suggestions for improving synthesis"
    for diag_fmt in ("pretty", "jsonl"):
        stderr = stderr_of(root / "fanouts.sv", "fanouts", work, "--diag-fmt", diag_fmt)
        assert stderr.splitlines()[-1] == warning, stderr
    assert warning not in stderr_of(root / "fanouts.sv", "fanouts", work, "-q")
    clean = root / "clean.sv"
    clean.write_text("module clean(input a, output o);\n  assign o = ~a;\nendmodule\n")
    stderr = stderr_of(clean, "clean", root / "unwarned")
    assert "suggestions for improving synthesis" not in stderr, stderr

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
