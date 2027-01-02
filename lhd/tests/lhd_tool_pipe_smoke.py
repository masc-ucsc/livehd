#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""State-to-state DOT, including hierarchy, memory ports and focused walks."""

import json
import os
import re
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])


def lhd(*args, error=None, warning=None):
    run = subprocess.run(
        ["lhd/lhd", *map(str, args)],
        check=False,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert (run.returncode == 0) == (error is None), (args, run.stdout, run.stderr)
    if error:
        assert error in run.stdout + run.stderr, (args, error, run.stdout, run.stderr)
    if warning:
        assert warning in run.stderr, (args, warning, run.stderr)
    return run.stdout


def check(dot, nodes, edges):
    assert dot.startswith("digraph ") and dot.rstrip().endswith("}"), dot
    names = re.findall(r'^  "([^"]+)" \[', dot, re.MULTILINE)
    arrows = re.findall(r'^  "([^"]+)" -> "([^"]+)";', dot, re.MULTILINE)
    assert sorted(names) == sorted(nodes), dot
    assert sorted(arrows) == sorted(edges), dot


src = root / "pipe.sv"
src.write_text("""module lane(input clk, input [7:0] d, output [7:0] q);
  logic [7:0] stage;
  always_ff @(posedge clk) stage <= d + 3;
  assign q = stage ^ 8'h34;
endmodule
module core(input clk, input [7:0] data, input en, input [3:0] addr, output [7:0] out, output [7:0] count);
  logic [7:0] first;
  logic [7:0] mem [0:15];
  logic [3:0] index;
  logic valid;
  logic [7:0] last;
  logic [7:0] counter;
  wire [7:0] one, two;
  lane left(clk, first, one);
  lane right(clk, one, two);
  always_ff @(posedge clk) begin
    first <= data;
    index <= addr;
    valid <= en;
    if (valid) mem[index] <= two ^ {two[3:0],two[7:4]};
    last <= mem[addr+1'b1];
    counter <= counter + data;
  end
  assign out = last;
  assign count = counter;
endmodule
""")
lg, ln = f"lg:{root}/graphs", f"ln:{root}/units"
lhd("compile", src, "--top", "core", "--emit-dir", lg, "--emit-dir", ln)
src.unlink()  # Both saved formats must work without reopening the HDL.
dot = lhd("tools", "pipe", lg, "--top", "core")
assert dot == lhd("tool", "pipe", ln) == lhd("tools", "pipe", "--in", lg)
left, right, mem = "core.left.stage", "core.right.stage", "core.mem"
ports = {("core.index", mem), ("core.valid", mem), (right, mem), (mem, "core.last")}
edges = ports | {("core.first", left), (left, right), ("core.counter", "core.counter")}
check(dot, {name for edge in edges for name in edge}, edges)
for path, kind, line in [
    (left, "flop", 2),
    (right, "flop", 2),
    (mem, "memory", 8),
    ("core.last", "flop", 11),
]:
    row = next(row for row in dot.splitlines() if row.startswith(f'  "{path}" ['))
    assert f'kind="{kind}"' in row, row
    assert f'label="{path.removeprefix("core.")}"' in row, row
    for attr in ("src", "tooltip"):
        assert re.search(rf'{attr}="[^"]*pipe\.sv:{line}(:\d+)?"', row), row

for library in [lg, ln]:
    check(lhd("tools", "pipe", library, "--top", "lane"), {"lane.stage"}, set())
    check(
        lhd("tools", "pipe", library, "--target", "right.stage"),
        {left, right, mem},
        {(left, right), (right, mem)},
    )
    check(lhd("tools", "pipe", library, "--target", mem, "--depth=0"), {mem}, set())

# A two-hop walk reaches left, but stops before first. Check the file and the result envelope too.
out, result = root / "mem.dot", root / "result.json"
focus = ["tools", "pipe", ln, "--top", "core", "--target", "mem", "--depth", 2]
assert not lhd(*focus, "--emit", f"graphviz:{out}", "--result-json", result)
assert json.loads(result.read_text())["outputs"] == [str(out)]
check(
    out.read_text(),
    {left, right, mem, "core.index", "core.last", "core.valid"},
    ports | {(left, right)},
)
check(
    lhd("tools", "pipe", lg, "--target", "counter", "--depth", 10),
    {"core.counter"},
    {("core.counter", "core.counter")},
)

ambiguous = lhd("tools", "pipe", lg, "--target", "stage", error="ambiguous")
assert left in ambiguous and right in ambiguous
lhd("tools", "pipe", lg, "--target", "", error="nonempty")
lhd("tools", "pipe", lg, "--target", "missing", error="no register or memory")
lhd("tools", "pipe", lg, "--depth", 2, error="--target")
lhd("tools", "pipe", lg, "--target", "mem", "--depth", -1, error="non-negative")
lhd("tools", "pipe", lg, ln, error="one lg:DIR or ln:DIR")
lhd("tools", "pipe", lg, "--top", "missing", error="--top")
lhd("tools", "pipe", lg, "--emit-dir", f"graphviz:{root}", error="single DOT file")

# A post-uPass comb already has its imported result type. Re-elaborating
# the body would lose the declared width of the concatenation.
widths, pair = root / "Widths.prp", root / "Pair.prp"
widths.write_text("pub type Word = U8\n")
pair.write_text("""const w = import("Widths")
pub comb pack(hi:U4, lo:U4) -> (joined:w.Word) {
  joined = (lo, hi)#[..]
}
pub mod Pair(data:U8) -> (out:U8@[]) {
  reg first:U8 = 0
  reg last:U8 = 0
  out = last
  last = pack(hi=first#[0..=3], lo=first#[4..=7])
  first = data
}
""")
lg, ln = f"lg:{root}/pair_lg", f"ln:{root}/pair_ln"
lhd("compile", pair, "--emit-dir", lg, "--emit-dir", ln)
widths.unlink()
pair.unlink()
dot = lhd("tools", "pipe", ln, "--top", "Pair.Pair")
assert dot == lhd("tools", "pipe", lg, "--top", "Pair.Pair")
first, last = "Pair.Pair.first", "Pair.Pair.last"
check(dot, {first, last}, {(first, last)})
assert "Pair.prp:6:" in dot and "Pair.prp:7:" in dot

# A combinational array stores nothing: the path goes through it.
arr = root / "Arr.prp"
arr.write_text("""pub mod Arr(d:U8, i:U2, j:U2) -> (out:U8@[]) {
  reg a:U8 = 0
  reg b:U8 = 0
  mut t:[4]U8 = 0
  t[0] = a
  t[i] = d
  out = b
  b = t[j]
  a = d
}
""")
lg = f"lg:{root}/arr_lg"
lhd("compile", arr, "--emit-dir", lg)
a, b = "Arr.Arr.a", "Arr.Arr.b"
check(lhd("tools", "pipe", lg), {a, b}, {(a, b)})
check(lhd("tools", "pipe", lg, "--target", "a"), {a, b}, {(a, b)})
lhd("tools", "pipe", lg, "--target", "t", error="no register or memory")

# A direct memory-to-memory path and a clock-only path.
src.write_text("""module store(input clk, d, input [2:0] addr, output q, output [7:0] r);
  logic run, held;
  logic [7:0] a [0:7];
  logic [7:0] b [0:7];
  wire gated = clk & run;
  always_ff @(posedge clk) begin
    run <= d;
    a[addr] <= {8{d}};
    b[addr] <= a[addr + 1'b1];
  end
  always_ff @(posedge gated) held <= d;
  assign r = b[addr];
  assign q = held;
endmodule
""")
lg = f"lg:{root}/store"
lhd("compile", src, "--emit-dir", lg)
check(
    lhd("tools", "pipe", lg),
    {"store.a", "store.b", "store.run", "store.held"},
    {("store.a", "store.b")},
)
check(lhd("tools", "pipe", lg, "--target", "run"), {"store.run"}, set())

# Split register bits share a node and all their neighbors. Independent registers
# on one line and the same bus in a second instance stay separate.
src.write_text(r"""module bits(input clk, input [1:0] d, output [1:0] q);
  logic a, b;
  logic \pack[0] , \pack[1] ;
  logic x, y;
  always_ff @(posedge clk) begin
    a <= d[0];
    b <= d[1];
    \pack[0] <= a;
    \pack[1] <= b ^ a;
    x <= \pack[0] ;
    y <= \pack[1] ;
  end
  assign q = {x, y};
endmodule
module banks(input clk, input [3:0] d, output [3:0] q);
  bits one(clk, d[1:0], q[1:0]);
  bits two(clk, d[3:2], q[3:2]);
endmodule
""")
lg, ln = f"lg:{root}/bits_lg", f"ln:{root}/bits_ln"
lhd("compile", src, "--top", "banks", "--emit-dir", lg, "--emit-dir", ln)
bus_edges = {("a", "pack"), ("b", "pack"), ("pack", "x"), ("pack", "y")}
paths = {"banks.one.", "banks.two."}
for library in (lg, ln):
    dot = lhd("tools", "pipe", library)
    check(
        dot,
        {p + n for p in paths for n in ("a", "b", "pack", "x", "y")},
        {(p + a, p + b) for p in paths for a, b in bus_edges},
    )
    assert re.search(
        r'"banks.one.pack" \[label="one.pack".*src="[^"]*pipe\.sv:3:', dot
    ), dot
    bus = lhd("tools", "pipe", library, "--target", "one.pack")
    assert bus == lhd("tools", "pipe", library, "--target", "one.pack[1]")
    check(
        bus,
        {"banks.one." + n for n in ("a", "b", "pack", "x", "y")},
        {("banks.one." + a, "banks.one." + b) for a, b in bus_edges},
    )
    check(
        lhd("tools", "pipe", library, "--target", "one.a"),
        {"banks.one.a", "banks.one.pack"},
        {("banks.one.a", "banks.one.pack")},
    )

# Do not invent a combinational path across an instance with no implementation.
src.write_text("""module black(input clk, input d, output q);
  wire x;
  logic a, b;
  always @(posedge clk) a <= d;
  hidden box(.din(a), .dout(x));
  always @(posedge clk) b <= x;
  assign q = b;
endmodule
""")
lg = f"lg:{root}/black"
lhd("compile", src, "--emit-dir", lg, "--", "--ignore-unknown-modules")
check(lhd("tools", "pipe", lg, warning="pipe-opaque"), {"black.a", "black.b"}, set())
