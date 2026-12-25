#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""`lhd tool register` lists state, and `lhd tool diff --memory --register` explains what `lhd pass semdiff` could not pair."""

import json
import os
import shlex
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"]) / "state_diff"
root.mkdir()
LIB = "tech/lhdfake2n/base/cells.lib"
KINDS = ["--memory", "--register"]


def write(name, text):
    path = root / name
    path.write_text(text)
    return path


def lhd(*args, fails=False):
    run = subprocess.run(["lhd/lhd", *map(str, args)], text=True, capture_output=True, timeout=60)
    assert (run.returncode != 0) == fails, (args, run.stdout[-3000:], run.stderr[-3000:])
    return run


def records(*args):
    out = [json.loads(line) for line in lhd("tool", *args, "--diag-fmt", "json").stdout.splitlines()]
    assert all(r["schema_version"] == 1 for r in out), out
    return out


def diff(*args):
    """The differences and the summary, per kind of state."""
    found = {}
    for r in records("diff", *args):
        differences, _ = found.setdefault(r["t"].removesuffix("_diff"), ([], {}))
        if r["record"] == "summary":
            found[r["t"].removesuffix("_diff")] = (differences, r)
        else:
            assert not found[r["t"].removesuffix("_diff")][1], "the summary is the last record"
            differences.append(r)
    for differences, summary in found.values():
        assert summary["identical"] == (not differences), (differences, summary)
        assert summary["unlisted_a"] == summary["unlisted_b"] == 0, summary
        paired = summary["by_name"] + summary["by_structure"] + summary["by_storage"] + summary["candidates"]
        assert summary["a"] == paired + summary["grouped_a"] + summary["only_a"], summary
    return found


def changed(row):
    return {f["name"]: (f["a"], f["b"]) for f in row["fields"] if f["different"]}


def paths(row):
    return tuple(row[side]["paths"] if row[side] else [] for side in "ab")


base = """module store(input clk, we, input [3:0] wa, a, input [7:0] d, output [7:0] x);
  reg [7:0] cells [0:15];
  assign x = cells[a];
  always @(posedge clk) if (we) cells[wa] <= d;
endmodule
module count(input clk, rst, en, input [7:0] d, output [7:0] q);
  reg [7:0] total;
  assign q = total;
  always @(posedge clk) if (rst) total <= 0; else if (en) total <= total + d;
endmodule
module top(input clk, rst, we, input [3:0] wa, a, input [7:0] d, output [7:0] x, q);
  store s(clk, we, wa, a, d, x);
  count c(clk, rst, we, d, q);
endmodule
"""

pyrope = """mod store(clock:Clock, we:Bool, wa:U4, a:U4, d:U8) -> (x:U8@[0]) {
  reg cells:[16]U8 = nil
  x = cells[a]
  if we { cells[wa] = d }
}
mod count(clock:Clock, reset:Reset, en:Bool, d:U8) -> (q:U8@[]) {
  reg sum:U8 = 0
  q = sum
  if en { wrap sum = sum + d }
}
pub mod top(clock:Clock, reset:Reset, we:Bool, wa:U4, a:U4, d:U8) -> (x:U8@[], q:U8@[]) {
  const s = store(clock=clock, we=we, wa=wa, a=a, d=d)
  const c = count(clock=clock, reset=reset, en=we, d=d)
  x = s
  q = c
}
"""

BASE = write("base.v", base)


def variant(name, *changes):
    text = base
    for old, new in changes:
        assert old in text, old
        text = text.replace(old, new)
    return write(name, text)


def same():
    copy = variant("same.v", ("module store", "// moved down\nmodule store"))  # source lines are not differences
    found = diff(BASE, copy, *KINDS, "--top", "top")
    assert all(not rows and s["by_name"] == s["a"] == s["b"] == 1 for rows, s in found.values()) and len(found) == 2, found
    text = lhd("tool", "diff", BASE, copy, *KINDS, "--top", "top", "--diag-fmt", "pretty").stdout
    assert text.count("identical\n") == 2 and "->" not in text, text
    assert set(diff(BASE, copy, "--memory", "--top", "top")) == {"memory"}
    rows, summary = diff(BASE, copy, "--memory", "--keep-hierarchy", "--top", "top")["memory"]
    assert not rows and summary["a"] == summary["b"] == 1 and summary["identical"], (rows, summary)


def renamed():
    other = variant("renamed.v", ("cells", "bank"), ("total", "tally"))
    found = diff(BASE, other, *KINDS, "--top", "top")
    for kind, old, new in (("memory", "top.s.cells", "top.s.bank"), ("register", "top.c.total", "top.c.tally")):
        (row,), summary = found[kind]
        assert (row["status"], row["how"], paths(row), changed(row)) == ("paired", "structure", ([old], [new]), {}), row
        assert summary["by_structure"] == 1 and summary["different"] == 0, summary


def resized():
    other = variant("resized.v", ("cells", "bank"), ("[0:15]", "[0:31]"))
    (row,), summary = diff(BASE, other, "--memory", "--top", "top")["memory"]
    assert (row["status"], paths(row), changed(row)) == ("candidate", (["top.s.cells"], ["top.s.bank"]), {"depth": ("16", "32")}), row
    assert "another shape" in row["reason"] and (summary["candidates"], summary["by_structure"]) == (1, 0), (row, summary)
    # A guess is never said to be a pair.
    text = lhd("tool", "diff", BASE, other, "--memory", "--top", "top", "--diag-fmt", "pretty").stdout
    assert "candidate top.s.cells -> top.s.bank" in text and "depth 16 -> 32" in text and "identical" not in text, text


def moved():
    other = variant("moved.v", ("module top(input clk, rst, we, input [3:0] wa, a, input [7:0] d, output [7:0] x, q);\n  store s(",
                                "module box(input clk, we, input [3:0] wa, a, input [7:0] d, output [7:0] x);\n  store kept(clk, we, wa, a, d, x);\nendmodule\n"
                                "module top(input clk, rst, we, input [3:0] wa, a, input [7:0] d, output [7:0] x, q);\n  box b("))
    rows, summary = diff(BASE, other, "--memory", "--top", "top")["memory"]
    (row,) = rows
    assert (row["record"], row["module"], paths(row)) == ("instances", "store", (["s"], ["b.kept"])) and summary["by_name"] == 1, (row, summary)
    # The module is gone, and its memory is now under another instance.
    flat = write("flat.v", other.read_text().replace("store", "vault"))
    (row,), summary = diff(BASE, flat, "--memory", "--top", "top")["memory"]
    assert row["status"] in ("candidate", "paired") and paths(row) == (["top.s.cells"], ["top.b.kept.cells"]) and not changed(row), row


def missing():
    other = variant("missing.v", ("store s(clk, we, wa, a, d, x);", "assign x = d ^ wa ^ a;"))
    (row,), summary = diff(BASE, other, "--memory", "--top", "top")["memory"]
    assert (row["status"], paths(row), summary["only_a"], summary["b"]) == ("only_a", (["top.s.cells"], []), 1, 0), (row, summary)
    (row,), summary = diff(other, BASE, "--memory", "--top", "top")["memory"]
    assert (row["status"], paths(row), summary["only_b"], summary["a"]) == ("only_b", ([], ["top.s.cells"]), 1, 0), (row, summary)


def ports():
    other = variant("ports.v", ("assign x = cells[a];", "assign x = cells[a]\n    ^ cells[wa];"))
    (row,), summary = diff(BASE, other, "--memory", "--top", "top")["memory"]
    assert row["how"] == "name" and changed(row) == {"reads": ("1", "2")} and summary["different"] == 1, row
    (port,) = row["ports"]
    assert port.startswith("b r") and "top.wa" in port and "ports.v:3:" in port, row


def ambiguous():
    def arrays(count, name):
        return write(f"arrays{count}.v", f"""module arrays(input clk, input [31:0] we, input [3:0] wa, a, input [7:0] d, output [{count * 8 - 1}:0] x);
  genvar g;
  generate for (g = 0; g < {count}; g = g + 1) begin : rows
    reg [7:0] {name} [0:15];
    always @(posedge clk) if (we[g]) {name}[wa] <= d;
    assign x[g*8+:8] = {name}[a];
  end endgenerate
endmodule
""")
    (row,), summary = diff(arrays(32, "left"), arrays(16, "right"), "--memory")["memory"]
    assert (row["status"], row["a"]["count"], row["b"]["count"]) == ("group", 32, 16), row
    assert (summary["grouped_a"], summary["grouped_b"], summary["candidates"]) == (32, 16, 0), summary


def languages():
    prp = write("mixed.prp", pyrope)
    found = diff(BASE, prp, *KINDS, "--ref-top", "top", "--impl-top", "mixed.top")
    assert found["memory"][0] == [] and found["memory"][1]["by_name"] == 1, found
    (row,), _ = found["register"]
    assert row["how"] == "structure" and paths(row) == (["top.c.total"], ["mixed.top.c.sum"]) and not changed(row), row


def folded_reset():
    """A reset inside the data logic may be the reset of the other side: unknown, not different."""
    folded = variant("folded.v", ("if (rst) total <= 0; else if (en) total <= total + d;", "total <= {8{~rst}} & (en ? total + d : total);"))
    rows, summary = diff(folded, BASE, "--register", "--top", "top")["register"]
    assert not rows and summary["by_name"] == 1, (rows, summary)
    (r,) = records("register", folded, "--top", "top", "--workdir", root / "folded_w")
    assert (r["reset"], r["initial"], r["enable"]) == ("logic", "none", None), r


def variants():
    """The readers number the variants of a module in source order: the instance paths pair them."""
    ff = """module ff #(parameter W=1) (input clk, input [W-1:0] d, output reg [W-1:0] q);
  always @(posedge clk) q <= d;
endmodule
module top(input clk, input [31:0] d, output [31:0] x, output [15:0] y, output [7:0] z);
"""
    data, half = "  ff #(32) data(clk, d, x);\n", "  ff #(16) half(clk, d[15:0], y);\n"
    first = write("variants_a.v", ff + data + half + "endmodule\n")
    for name, body in (("swapped", half + data), ("shifted", "  ff #(8) extra(clk, d[7:0], z);\n" + data + half)):
        for a, b, more in ((first, write(f"variants_{name}.v", ff + body + "endmodule\n"), "b"), (write(f"variants_{name}.v", ff + body + "endmodule\n"), first, "a")):
            rows, summary = diff(a, b, "--register", "--top", "top")["register"]
            extra = name == "shifted"
            assert summary["by_name"] == 2 and summary["different"] == 0 and summary[f"only_{more}"] == extra, (rows, summary)
            assert [paths(r) for r in rows] == ([([], ["top.extra.q"]) if more == "b" else (["top.extra.q"], [])] if extra else []), rows
    # A real change of a width is still one.
    other = write("variants_resized.v", ff + data + half.replace("16", "12").replace("15:0", "11:0") + "endmodule\n")
    (row,), summary = diff(first, other, "--register", "--top", "top")["register"]
    assert (row["status"], paths(row), changed(row)) == ("paired", (["top.half.q"], ["top.half.q"]), {"width": ("16", "12")}), (row, summary)


def reset_spelling():
    """An array cleared by writes, or as a whole, has the reset of a declared one."""
    rtl = write("clear.v", """module clear(input clock, reset, we, input [1:0] wa, ra, input [7:0] d, output [7:0] q, q2);
  reg [7:0] m [0:3]; reg [3:0][7:0] n;
  assign q = m[ra], q2 = n[ra];
  always @(posedge clock) if (reset) begin for (int i = 0; i < 4; i = i + 1) m[i] <= 0; end else if (we) m[wa] <= d;
  always @(posedge clock) if (reset) n <= 0; else if (we) n[wa] <= d;
endmodule
""")
    prp = write("clear.prp", """pub mod clear(clock:Clock, reset:Reset, we:Bool, wa:U2, ra:U2, d:U8) -> (q:U8@[], q2:U8@[]) {
  reg m:[4]U8 = 0
  reg n:[4]U8 = 0
  q = m[ra]
  q2 = n[ra]
  if we { m[wa] = d; n[wa] = d }
}
""")
    rows, summary = diff(rtl, prp, "--memory", "--ref-top", "clear", "--impl-top", "clear.clear")["memory"]
    assert not rows and summary["by_name"] == 2, (rows, summary)
    # Clearing one entry is not a reset of the array, and no reset is a difference.
    one = write("clear_one.v", rtl.read_text().replace("for (int i = 0; i < 4; i = i + 1) m[i] <= 0;", "m[2] <= 0;").replace("if (reset) n <= 0; else ", ""))
    rows, summary = diff(rtl, one, "--memory", "--top", "clear")["memory"]
    assert {r["a"]["paths"][0]: changed(r) for r in rows} == {"clear.m": {"reset": ("sync", "entry-writes")}, "clear.n": {"reset": ("sync", "none")}}, rows


def instances():
    """The instance that differs is the one named."""
    text = """module leaf(input clk, input [7:0] d, output reg [7:0] q);
  always @(posedge clk) q <= d;
endmodule
module top(input clk, input [7:0] d, output [7:0] q0, q1, q2);
  leaf u0(clk, d, q0);
  leaf u1(clk, q0, q1);
  leaf u2(~clk, q1, q2);
endmodule
"""
    a, b = write("leaf_a.v", text), write("leaf_b.v", text.replace("u1(clk", "u1(~clk"))
    (row,), summary = diff(a, b, "--register", "--top", "top")["register"]
    assert paths(row) == (["top.u1.q"], ["top.u1.q"]) and changed(row) == {"edge": ("posedge", "negedge")}, row
    assert (row["instances_compared"], row["instances_different"], summary["different"]) == (3, 1, 1), (row, summary)


def wrapped():
    """A wrapper on one side has no partner, whichever side it is."""
    text = """module core(input clk, input [7:0] d, output reg [7:0] q);
  reg [7:0] m [0:15]; reg [3:0] p;
  always @(posedge clk) begin p <= p + 1; m[p] <= d; q <= m[d[3:0]]; end
endmodule
"""
    core = write("core.v", text)
    wrap = write("wrap.v", text + "module wrap(input clk, input [7:0] d, output [7:0] q);\n  core c(clk, d, q);\nendmodule\n")
    for a, b, tops, at in ((wrap, core, ("wrap", "core"), (["c"], ["(top)"])), (core, wrap, ("core", "wrap"), (["(top)"], ["c"]))):
        found = diff(a, b, *KINDS, "--ref-top", tops[0], "--impl-top", tops[1])
        for kind, count in (("memory", 1), ("register", 2)):
            (row,), summary = found[kind]
            assert (row["record"], row["module"], paths(row)) == ("instances", "core", at) and summary["by_name"] == count, found


def other_kind():
    """A register on one side and a memory on the other are one record."""
    rtl = write("one.v", """module top(input clock, we, input [7:0] d, output [7:0] q);
  reg [7:0] r;
  assign q = r;
  always @(posedge clock) if (we) r <= d;
endmodule
""")
    prp = write("one.prp", """pub mod top(clock:Clock, we:Bool, a:U2, d:U8) -> (q:U8@[]) {
  reg r:[4]U8 = nil
  q = r[a]
  if we { r[a] = d }
}
""")
    for kinds in (KINDS, KINDS[:1], KINDS[1:]):
        found = diff(rtl, prp, *kinds, "--ref-top", "top", "--impl-top", "one.top")
        assert len(found) == len(kinds)
        for (row,), summary in found.values():
            assert (row["status"], paths(row), changed(row)) == ("paired", (["top.r"], ["one.top.r"]), {"bits": ("8", "32")}), row
            assert {f["name"]: (f["a"], f["b"]) for f in row["fields"]}["kind"] == ("flop", "memory") and summary["different"] == 1, (row, summary)


def released():
    """The enable that a mapped register gets from its reset does not hold it."""
    src = write("released.v", """module released(input clk, input arst, en, input [3:0] d, output reg [3:0] a, b);
  always @(posedge clk or posedge arst) if (arst) a <= 4'd3; else a <= d;
  always @(posedge clk or posedge arst) if (arst) b <= 4'd3; else if (en) b <= d;
endmodule
""")
    lhd("pass", "liberty", "gensim", LIB, "--emit-dir", f"lg:{root}/released_models")
    lhd("synth", src, "--top", "released", "--set", f"synth.liberty={LIB}", "--set", "synth.timing=false", "--workdir", root / "released_w",
        "--emit-dir", f"lg:{root}/released_net", "-q")
    models = ("--lib", f"lg:{root}/released_models")
    rows, summary = diff(src, f"lg:{root}/released_net", "--register", "--top", "released", *models)["register"]
    assert not any(map(changed, rows)) and summary["by_name"] == 2, (rows, summary)
    got = {r["name"]: r["enable"] for r in records("register", f"lg:{root}/released_net", *models)}
    assert got["a"] is not True, got


def usage():
    def refuse(text, *args):
        got = lhd(*args, fails=True)
        assert text in got.stdout + got.stderr, got

    refuse("do not combine", "tool", "diff", BASE, BASE, "--memory", "--match")
    refuse("do not combine", "tool", "diff", BASE, BASE, "--register", "--structural")
    refuse("exactly two designs", "tool", "diff", BASE, "--memory")
    refuse("does not take --memory", "tool", "tree", BASE, "--memory")
    refuse("belong to lhd tool diff", "compile", BASE, "--register")
    refuse("top 'nosuch' not found in a", "tool", "diff", BASE, BASE, "--memory", "--top", "nosuch")
    (rows, summary) = diff(BASE, BASE, "--memory", "--top", "top", "depth>16")["memory"]
    assert summary["a"] == summary["b"] == 0 and not rows, summary


def hint():
    """semdiff and lec name the command only for the kinds they did not pair, and it runs as printed."""
    other = variant("hinted.v", ("cells", "bank"), ("[0:15]", "[0:31]"), ("total", "tally"))
    third = variant("agreed.v", ("cells", "bank"))
    for name, src in (("base", BASE), ("hinted", other), ("agreed", third)):
        lhd("compile", src, "--top", "top", "--workdir", root / f"{name}_w", "--emit-dir", f"lg:{root}/{name}_lg", "-q")

    def semdiff(impl, *more):
        text = lhd("pass", "semdiff", "--ref", f"lg:{root}/base_lg", "--impl", f"lg:{root}/{impl}_lg", "--top", "top", *more).stdout
        return [line for line in text.splitlines() if "lhd tool diff" in line], text

    (line,), text = semdiff("hinted", "--stats")
    command = shlex.split(line[line.index("lhd tool diff"):])
    assert "--memory" in command and "--register" not in command, line
    ran = lhd(*command[1:], "--diag-fmt", "pretty").stdout
    assert "candidate top.s.cells -> top.s.bank" in ran, ran
    # The hint is the only new line.
    assert text.replace(line + "\n", "").count("lhd tool diff") == 0 and "semdiff[stats]: memories  ref 0/1 paired" in text, text
    assert semdiff("agreed", "--stats")[0] == [] and semdiff("hinted", "--stats", "-q")[0] == []

    one_hot = write("hot.v", """module ring(input clk, rst, en, output hit);
  reg [9:0] hot;
  assign hit = hot[9];
  always @(posedge clk) if (rst) hot <= 1; else if (en) hot <= {hot[8:0], hot[9]};
endmodule
""")
    binary = write("binary.v", """module ring(input clk, rst, en, output hit);
  reg [3:0] n;
  assign hit = n == 9;
  always @(posedge clk) if (rst) n <= 0; else if (en) n <= n == 9 ? 0 : n + 1;
endmodule
""")
    args = ("lec", "--set", "formal.effort=proof", "--set", "formal.bound=4", "--ref", binary, "--impl", one_hot, "--top", "ring")
    text = lhd(*args, "--workdir", root / "ring_w").stdout
    (line,) = [line for line in text.splitlines() if "lhd tool diff" in line]
    command = shlex.split(line[line.index("lhd tool diff"):])
    assert "limits the proof" in text and "--register" in command and "--memory" not in command, text
    assert "ring.hot" in lhd(*command[1:], "--diag-fmt", "pretty").stdout, line
    assert "lhd tool diff" not in lhd(*args, "--workdir", root / "quiet_w", "-q").stdout


def registers():
    src = write("regs.v", """module regs(input clk, rst, arst_n, en, input [7:0] d, output reg [7:0] plain, held, output reg [3:0] fast, output reg open);
  always @(posedge clk) plain <= d;
  always @(posedge clk) if (rst) held <= 8'd3; else if (en) held <= d;
  always @(negedge clk or negedge arst_n) if (!arst_n) fast <= 0; else fast <= d[3:0];
  always @* if (en) open = d[0];
endmodule
""")
    got = {r["name"]: r for r in records("register", src, "--top", "regs", "--workdir", root / "regs_w")}
    assert set(got) == {"plain", "held", "fast", "open"} and all(r["t"] == "register" for r in got.values()), got
    seen = {n: (r["kind"], r["width"], r["edge"], r["reset"], r["reset_net"], r["enable"]) for n, r in got.items()}
    assert seen["plain"] == ("flop", 8, "posedge", "none", None, False), seen
    assert seen["held"] == ("flop", 8, "posedge", "sync", "regs.rst", True) and got["held"]["initial"] == "3", got["held"]
    assert seen["fast"] == ("flop", 4, "negedge", "async", "regs.arst_n", False) and got["fast"]["reset_active"] == "low", got["fast"]
    assert seen["open"][:2] == ("latch", 1), seen
    assert "regs.v:1:" in got["held"]["src"], got["held"]
    few = records("register", src, "--top", "regs", "--workdir", root / "regs_w", "reset=none", "width>=8")
    assert [r["name"] for r in few] == ["plain"], few


def mapped():
    """A netlist against its source, with the models of the cells."""
    src = write("mapped.prp", pyrope)
    lhd("pass", "liberty", "gensim", LIB, "--emit-dir", f"lg:{root}/models")
    lhd("synth", src, "--top", "top", "--set", f"synth.liberty={LIB}", "--set", "synth.memory=flops", "--set", "synth.timing=false",
        "--workdir", root / "mapped_w", "--emit-dir", f"lg:{root}/mapped_net", "-q")
    found = diff(src, f"lg:{root}/mapped_net", *KINDS, "--ref-top", "mapped.top", "--lib", f"lg:{root}/models")
    (row,), summary = found["memory"]
    assert row["how"] == "storage" and paths(row)[0] == ["mapped.top.s.cells"] and summary["by_storage"] == 1, (row, summary)
    rows, summary = found["register"]
    assert summary["by_name"] + summary["by_structure"] == summary["a"] == summary["b"] == 1 and not any(map(changed, rows)), (rows, summary)
    (r,) = records("register", f"lg:{root}/mapped_net", "--lib", f"lg:{root}/models")
    assert (r["kind"], r["width"], r["cells"]) == ("flop", 8, 8) and r["cell"], r


with ThreadPoolExecutor() as pool:
    checks = (same, renamed, resized, moved, missing, ports, ambiguous, languages, folded_reset, variants, reset_spelling, instances, wrapped,
              other_kind, released, usage, hint, registers, mapped)
    for job in [pool.submit(check) for check in checks]:
        job.result()
