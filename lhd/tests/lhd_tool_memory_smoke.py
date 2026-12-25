#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""`lhd tool memory` tells what a memory became and which access asked for each port."""

import json
import os
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"]) / "tool_memory"
root.mkdir()
LIB = "tech/lhdfake2n/base/cells.lib"
REALIZATIONS = {"inferred-ram", "combinational-array", "file-preloaded", "registers", "bound-macro", "unknown"}


def write(name, text):
    path = root / name
    path.write_text(text)
    return path


def line_of(path, text):
    """The 1-based line of the only source line with `text`."""
    lines = [i for i, line in enumerate(path.read_text().splitlines(), 1) if text in line]
    assert len(lines) == 1, (text, lines)
    return lines[0]


def lhd(*args, fails=False):
    run = subprocess.run(["lhd/lhd", *map(str, args)], text=True, capture_output=True, timeout=60)
    assert (run.returncode != 0) == fails, (args, run.stdout[-3000:], run.stderr[-3000:])
    return run


def inventory(*args):
    """The records, by instance path."""
    records = [json.loads(line) for line in lhd("tool", "memory", *args, "--diag-fmt", "json").stdout.splitlines()]
    for r in records:
        assert r["t"] == "memory" and r["schema_version"] == 1 and r["realization"] in REALIZATIONS, r
        if r["ports"] is not None:
            assert r["reads"] == sum("r" in p["kind"] for p in r["ports"]), r
    paths = [r["path"] for r in records]
    assert len(set(paths)) == len(paths), paths
    return {r["path"]: r for r in records}


def at(source, path, text):
    """Whether a `file:line:column` location is on the source line with `text`."""
    return source.split(":")[-2 if source.count(":") > 1 else -1] == str(line_of(path, text))


# 32 banks of 256 rows of 88 bits. Every write updates one half of the row.
bank_text = """mod bank(clock:Clock, row:U8, half:U2, d:U88) -> (q:U88@[1]) {
  reg rows:[256]U88:[ports="1r1w"] = nil
  reg out:U88 = nil
  q = out
  out = rows[row]
  if half#[0] == 1 {
    rows[row]#[0..=43] = d#[0..=43]   // low half
  }
  if half#[1] == 1 {
    rows[row]#[44..=87] = d#[44..=87] // high half
  }
}
pub mod data(clock:Clock, row:U8, half:U64, d:U88) -> (q:U2816@[1]) {
  for i in 0..<32 {
    const one = bank(clock=clock, row=row, half=half#[i*2..+2], d=d)
    q#[i*88..+88] = one
  }
}
"""

# One read more than the array needs, and the source line that asks for it.
extra_text = """mod store(wa:U4, d:U8, we:Bool, a:U4, b:U4, dbg:U4) -> (x:U8@[0], y:U8@[0], z:U8@[0]) {
  reg cells:[16]U8 = nil
  x = cells[a]
  y = cells[b]
  z = cells[dbg] // probe
  if we { cells[wa] = d }
}
mod tiny(i:U2, d:U8, we:Bool) -> (o:U8@[0]) {
  reg regs:[4]U8 = 0
  o = regs[i]
  if we { regs[i] = d }
}
pub mod top(wa:U4, d:U8, we:Bool, a:U4, b:U4, dbg:U4) -> (x:U8@[0], y:U8@[0], z:U8@[0], u:U8@[0], v:U8@[0]) {
  const left = store(wa=wa, d=d, we=we, a=a, b=b, dbg=dbg)
  const right = store(wa=wa, d=d, we=we, a=b, b=a, dbg=dbg)
  const few = tiny(i=a#[0..=1], d=d, we=we)
  x = left.x
  y = left.y
  z = left.z
  u = right.x ^ right.y ^ right.z
  v = few
}
"""

verilog_text = """module store(input clk, we, input [3:0] wa, a, b, dbg, input [7:0] d, output [7:0] x, y, z);
  reg [7:0] cells [0:15];
  assign x = cells[a];
  assign y = cells[b];
  assign z = cells[dbg]; // probe
  always @(posedge clk) if (we) cells[wa] <= d;
endmodule
module top(input clk, we, input [3:0] wa, a, b, dbg, input [7:0] d, output [7:0] x, y, z, u, v, w);
  store left(clk, we, wa, a, b, dbg, d, x, y, z);
  store right(.clk(clk), .we(we), .wa(wa), .a(b), .b(a), .dbg(dbg), .d(d), .x(u), .y(v), .z(w));
endmodule
"""

macro_text = """module top(input clk, we, input [2:0] a, b, input [4:0] d, output [4:0] q);
  wire [4:0] mid;
  test_sram first(.CLK(clk), .WE(we), .A(a), .D(d), .Q(mid));
  test_sram second(.CLK(clk), .WE(we), .A(a), .D(mid), .Q(q));
endmodule
"""

sram_view = """
library(sram_view) {
 type(DATA) { bit_width: 5; bit_from: 4; bit_to: 0; }
 type(ADDR) { bit_width: 3; bit_from: 2; bit_to: 0; }
 cell(test_sram) {
  memory() { type: ram; address_width: 3; word_width: 5; }
  pin(CLK) { direction: input; clock: true; }
  pin(WE) { direction: input; }
  bus(A) { direction: input; bus_type: ADDR; }
  bus(D) { direction: input; bus_type: DATA;
    memory_write() { address: A; clocked_on: CLK; enable: WE; }
  }
  bus(Q) { direction: output; bus_type: DATA;
    memory_read() { address: A; }
    timing() { related_pin: "CLK"; timing_type: rising_edge; }
  }
 }
}
"""


def bank():
    src = write("bank.prp", bank_text)
    got = inventory(src, "--top", "data", "--workdir", root / "bank_w")
    assert len(got) == 32, list(got)
    assert len({r["group"] for r in got.values()}) == 1 and all(r["banks"] == 32 for r in got.values()), got
    for r in got.values():
        assert (r["depth"], r["width"], r["bits"], r["lanes"]) == (256, 88, 256 * 88, 2), r
        assert r["realization"] == "inferred-ram" and r["array"] == "rows" and r["spec"] == "ports=1r1w", r
        assert r["src"] and at(r["src"], src, "reg rows"), r
        assert (r["reads"], r["read_addresses"], r["write_addresses"], r["addresses"]) == (1, 1, 1, 1), r
        # Both halves are at one row, and the memory has one masked port for them.
        (group,) = r["write_groups"]
        assert r["writes"] == 1 and group["lanes"] == [0, 1] and group["one_masked_port"], r
        write_port, read_port = r["ports"]
        assert write_port["kind"] == "w" and write_port["src_kind"] == "access" and group["accesses"] == 2, r
        assert at(write_port["src"][0], src, "low half") and at(write_port["src"][1], src, "high half"), r
        assert read_port["kind"] == "r" and read_port["rw_capable"] and at(read_port["src"][0], src, "out = rows[row]"), r
        assert read_port["address"]["id"] == write_port["address"]["id"] == group["address"], r
        assert read_port["address"]["net"].endswith(".row"), r
        # The register after the array is not part of its latency.
        assert read_port["latency"] == 0 and read_port["data_registered"] and not read_port["address"]["registered"], r
    text = lhd("tool", "memory", src, "--top", "data", "--workdir", root / "bank_w", "--diag-fmt", "pretty").stdout
    assert text.count("one masked port for 2 accesses") == 32 and "32 banks" in text, text[:2000]


def check_ports(got, src, top):
    left, right = got[f"{top}.left.cells"], got[f"{top}.right.cells"]
    for r in (left, right):  # a module used twice is two memories
        assert (r["module"].split(".")[-1], r["reads"], r["writes"], r["addresses"], r["latency"]) == ("store", 3, 1, 4, 0), r
        (probe,) = [p for p in r["ports"] if any(at(s, src, "// probe") for s in p["src"])]
        assert probe["kind"] == "r" and probe["address"]["net"] == f"{top}.dbg", r
        assert r["reset"] == "none" and r["initial"] == "none" and r["preload"] is None, r
    # One net keeps one id in both instances, whatever the port it enters by.
    nets = [{p["address"]["net"]: p["address"]["id"] for p in r["ports"]} for r in (left, right)]
    assert nets[0] == nets[1] and set(nets[0]) == {f"{top}.{n}" for n in ("wa", "a", "b", "dbg")}, nets
    assert left["ports"][1]["address"]["net"] != right["ports"][1]["address"]["net"], (left, right)


def ports():
    src = write("extra.prp", extra_text)
    got = inventory(src, "--top", "top", "--workdir", root / "extra_w")
    assert set(got) == {"extra.top.left.cells", "extra.top.right.cells", "extra.top.few.regs"}, list(got)
    check_ports(got, src, "extra.top")
    # Filters use the fields of the record.
    args = [src, "--top", "top", "--workdir", root / "extra_w"]
    assert set(inventory("reads>1", *args)) == {"extra.top.left.cells", "extra.top.right.cells"}
    assert set(inventory("depth=4", *args)) == {"extra.top.few.regs"}
    assert set(inventory("module~store", "path~right", *args)) == {"extra.top.right.cells"}
    assert set(inventory("right", *args)) == {"extra.top.right.cells"}
    assert not inventory("depth>1000", *args)
    few = lhd("tool", "memory", *args, "--max", "1", "--diag-fmt", "json")
    assert len(few.stdout.splitlines()) == 1 and "1 of 3 memories" in few.stderr, few
    assert "tool memory takes one lg: library" in lhd("tool", "memory", fails=True).stdout


def verilog():
    src = write("extra.v", verilog_text)
    got = inventory(src, "--top", "top", "--workdir", root / "verilog_w")
    assert set(got) == {"top.left.cells", "top.right.cells"}, list(got)
    check_ports(got, src, "top")
    assert all(r["src"] and at(r["src"], src, "reg [7:0] cells") for r in got.values()), got
    assert all(c == {"net": "top.clk", "edge": "posedge"} for r in got.values() for c in r["clocks"]), got


def arrays():
    src = write("table.prp", """pub mod table(clock:Clock, a:U2, i:U2, d:U8) -> (o:U8@[0]) {
  mut x = __memory((const addr=(i, a), const bits=8, const size=4, const din=(d, 0), const enable=(1, 1),
                    const fwd=1, const `type`=2, const wensize=1, const rdport=(0, 1)))
  o = x[0]
}
""")
    (r,) = inventory(src, "--top", "table", "--workdir", root / "table_w").values()
    assert r["realization"] == "combinational-array" and r["clocks"] == [], r
    assert (r["depth"], r["width"], r["reads"], r["writes"], r["ordering"]) == (4, 8, 1, 1, "fwd"), r


def indexed_reads():
    # Lifting the loop with the entire register array as an input used
    # to replace twelve explicit read addresses with a whole-array view.
    src = write("indexed.prp", """pub mod indexed(clock:Clock, addr:U132, wa:U11, data:U9) -> (q:U9@[]) {
  reg rows:[1280]U9 = nil
  mut codes:[12]U9 = nil
  for j in 0..<12 {
    const index = addr#[j*11..+11]
    codes[j] = rows[index%1280]
  }
  rows[wa%1280] = data
  mut x:U9 = 0
  for j in 0..<12 { x ^= codes[j] }
  q = x
}
""")
    got = inventory(src, "--top", "indexed.indexed", "--workdir", root / "indexed_w")
    r = got["indexed.indexed.rows"]
    assert (r["reads"], r["writes"], r["whole_array_read"]) == (12, 1, False), r


def groups():
    src = write("copies.prp", """type Entry = (data:U8, tag:U4)
pub mod copies(wa:U5, d:U32, e:Entry, we:Bool, a:U5, b:U5) -> (x:U32@[0], y:U32@[0], z:U8@[0], t:U4@[0]) {
  reg one:[32]U32 = 0
  reg two:[32]U32 = 0
  reg pair:[32]Entry = nil
  x = one[a]
  y = two[b]
  z = pair[a].data
  t = pair[a].tag
  if we {
    one[wa] = d
    two[wa] = d
    pair[wa].data = e.data
    pair[wa].tag = e.tag
  }
}
""")
    got = inventory(src, "--top", "copies.copies", "--workdir", root / "copies_w")
    one, two, data, tag = (got[f"copies.copies.{n}"] for n in ("one", "two", "pair.data", "pair.tag"))
    assert len(got) == 4 and one["replicas"] == two["replicas"] == 2 and one["replica_group"] == two["replica_group"] == one["path"], got
    assert one["reset"] == "sync" and one["reset_net"] == "copies.copies.reset" and one["initial"] == "constant", one
    # The fields of an entry are banks of one array, not copies.
    assert data["array"] == tag["array"] == "pair" and data["group"] == tag["group"] and data["banks"] == tag["banks"] == 2, got
    assert data["replicas"] == tag["replicas"] == 1 and data["replica_group"] is None, got


def contents():
    write("rows.hex", "01\n02\n03\n04\n")
    src = write("contents.v", f"""module contents(input clk, rst, we, input [1:0] a, b, input [7:0] d, output [7:0] q, output reg [7:0] r);
  reg [7:0] loaded [0:3];
  reg [7:0] cleared [0:3];
  integer i;
  initial $readmemh("{root}/rows.hex", loaded);
  assign q = loaded[a];
  always @(posedge clk) if (we) loaded[b] <= d;
  always @(posedge clk or posedge rst)
    if (rst) begin for (i = 0; i < 4; i = i + 1) cleared[i] <= 0; end
    else if (we) cleared[b] <= d;
  always @(posedge clk) r <= cleared[a];
endmodule
""")
    got = inventory(src, "--top", "contents", "--workdir", root / "contents_w")
    loaded, cleared = got["contents.loaded"], got["contents.cleared"]
    assert loaded["realization"] == "file-preloaded" and loaded["preload"].endswith("rows.hex") and loaded["initial"] == "file", loaded
    assert cleared["realization"] == "inferred-ram" and cleared["reset"] == "async" and cleared["reset_net"] == "contents.rst", cleared
    # Clearing the rows is the reset, not four more ports.
    assert cleared["writes"] == 1 and [p["data_registered"] for p in cleared["ports"] if p["kind"] == "r"] == [True], cleared


def resets():
    """Only a write that the active reset asks for is a reset write."""
    src = write("resets.v", """module resets(input clk, rst, rst_n, we, input [1:0] a, b, input [7:0] d, output [7:0] q0, q1, q2, q3, q4, q5);
  reg [7:0] idle [0:3], either [0:3], released [0:3], low [0:3], flushed [0:3], one [0:3];
  integer i;
  always @(posedge clk) begin if (!rst) idle[0] <= 8'h5a; if (we) idle[b] <= d; end
  always @(posedge clk) begin if (rst || we) either[3] <= 8'h11; if (we) either[b] <= d; end
  always @(posedge clk) begin if (rst_n) released[1] <= 8'h77; if (we) released[b] <= d; end
  always @(posedge clk) if (!rst_n) for (i = 0; i < 4; i = i + 1) low[i] <= 0; else if (we) low[b] <= d;
  always @(posedge clk) if (rst || a == 2) for (i = 0; i < 4; i = i + 1) flushed[i] <= 0; else if (we) flushed[b] <= d;
  always @(posedge clk) if (rst) one[2] <= 8'h33; else if (we) one[b] <= d;
  assign q0 = idle[a], q1 = either[a], q2 = released[a], q3 = low[a], q4 = flushed[a], q5 = one[a];
endmodule
""")
    got = inventory(src, "--workdir", root / "resets_w")
    counts = {r["name"]: (r["writes"], r["reset_writes"], r["reset"]) for r in got.values()}
    assert counts == {"idle": (2, 0, "none"), "either": (2, 0, "none"), "released": (2, 0, "none"), "low": (1, 4, "entry-writes"),
                      "flushed": (1, 4, "entry-writes"), "one": (1, 1, "entry-writes")}, counts
    # The reset of an array with write lanes enables them all; a packed array is cleared by one write.
    src = write("lanes.v", """module lanes(input clk, rst, we_all, input [1:0] we, wa, ra, input [7:0] d, output [7:0] q0, q1);
  reg [7:0] m [0:3]; reg [3:0][7:0] n;
  assign q0 = m[ra], q1 = n[ra];
  always @(posedge clk)
    if (rst) begin for (int i = 0; i < 4; i = i + 1) m[i] <= 0; end
    else begin if (we[0]) m[wa][3:0] <= d[3:0]; if (we[1]) m[wa][7:4] <= d[7:4]; end
  always @(posedge clk) if (rst) n <= 0; else if (we_all) n[wa] <= d;
endmodule
""")
    got = inventory(src, "--workdir", root / "lanes_w")
    m, n = got["lanes.m"], got["lanes.n"]
    assert (m["lanes"], m["writes"], m["reset_writes"], m["reset"]) == (2, 1, 4, "entry-writes"), m
    assert (n["writes"], n["reset"], n["reset_net"], n["whole_array_write"], n["initial"]) == (1, "sync", "lanes.rst", False, "none"), n


generate_text = """module bank(input clk, we, input [3:0] a, input [7:0] d, output [7:0] q);
  reg [7:0] m [0:15];
  always @(posedge clk) if (we) m[a] <= d;
  assign q = m[a];
endmodule
module banks(input clk, input [3:0] we, input [3:0] a, input [7:0] d, output [31:0] q, r, s, output [7:0] t, u);
  genvar g;
  generate for (g = 0; g < 4; g = g + 1) begin : rows
    reg [7:0] mem [0:15];
    always @(posedge clk) if (we[g]) mem[a] <= d;
    assign q[g*8+:8] = mem[a];
  end endgenerate
  generate for (g = 0; g < 4; g = g + 1) begin : unit
    bank cell_of(clk, we[g], a, d, r[g*8+:8]);
  end endgenerate
  bank list[3:0](clk, we, a, d, s);
  bank alone_0(clk, we[0], a, d, t);
  bank alone_1(clk, we[1], a, d, u);
endmodule
"""

generic_text = """mod g<D=8>(clock:Clock, a:Unsigned(max=D-1), we:Bool, d:U4) -> (o:U4@[0]) {
  reg m:[D]U4 = nil
  o = m[a]
  if we { m[a] = d }
}
pub mod generic(clock:Clock, a:U3, we:Bool, d:U4) -> (o:U4@[0], p:U4@[0]) {
  o = g<D=8>(clock=clock, a=a, we=we, d=d)
  p = g<D=16>(clock=clock, a=a, we=we, d=d)
}
"""


def copies():
    """The banks of a generate loop, and separate instances of one module."""
    src = write("banks.v", generate_text)
    got = inventory(src, "--top", "banks", "--workdir", root / "banks_w")
    sizes = {}
    for r in got.values():
        sizes.setdefault(r["group"], []).append(r["banks"])
    assert sorted(map(sorted, sizes.values())) == [[1], [1], [4] * 4, [4] * 4, [4] * 4], sizes
    assert {"banks.mem", "banks.alone_0.m", "banks.alone_1.m", "banks.list.m"} <= set(sizes), sizes

    src = write("generic.prp", generic_text)
    lhd("synth", src, "--top", "generic", "--set", f"synth.liberty={LIB}", "--set", "synth.memory=flops", "--set", "synth.timing=false",
        "--workdir", root / "generic_w", "--emit-dir", f"lg:{root}/generic_net", "-q")
    for args in ([src, "--workdir", root / "generic_i"], [f"lg:{root}/generic_net"]):
        got = inventory(*args, "--top", "generic")
        assert sorted((r["depth"], r["banks"]) for r in got.values()) == [(8, 1), (16, 1)], got


def stubs():
    """A module without contents is listed when it can be a memory."""
    src = write("stubs.v", """module ram(input clk, input [3:0] a, input [7:0] d, output [7:0] q);
endmodule
(* blackbox *) module sram_bb(input clk, input [3:0] a, input [7:0] d, output [7:0] q); endmodule
module unused(input [7:0] in); endmodule
module tied(input [7:0] in, output [7:0] out); assign out = 0; endmodule
module stubs(input clk, input [3:0] a, input [7:0] d, output [7:0] q, r, t);
  ram u0(clk, a, d, q);
  sram_bb u1(clk, a, d, r);
  unused u2(d);
  tied u3(d, t);
endmodule
""")
    got = inventory(src, "--top", "stubs", "--workdir", root / "stubs_w")
    assert {p: (r["realization"], r["cell"], r["ports"]) for p, r in got.items()} == {
        "stubs.u0": ("unknown", "ram", None), "stubs.u1": ("unknown", "sram_bb", None)}, got

    src = write("undefined.v", macro_text)
    text = lhd("tool", "memory", src, "--top", "top", "--workdir", root / "undefined_w", "--diag-fmt", "pretty", fails=True)
    assert "`-- --ignore-unknown-modules`" in text.stdout + text.stderr, text
    lines = lhd("tool", "memory", src, "--top", "top", "--workdir", root / "undefined_w", "--diag-fmt", "json", "--", "--ignore-unknown-modules").stdout
    found = [json.loads(line) for line in lines.splitlines()]
    assert [(r["path"], r["realization"]) for r in found if r["t"] == "memory"] == [("top.first", "unknown"), ("top.second", "unknown")], lines
    # The library decides what is a macro: a wrong path is not a design without one.
    for flag in ("synth.liberty", "synth.macro_liberty"):
        text = lhd("tool", "memory", src, "--set", f"{flag}={root}/nosuch.lib", fails=True).stdout
        assert "missing_file" in text and "nosuch.lib" in text, text


def offsets():
    """The access of an array that does not start at 0 is where the source says."""
    src = write("offsets.v", """module offsets(input clk, we, input [3:0] a, input [7:0] d, output [7:0] q, output reg [7:0] r);
  reg [7:0] m [4:13];
  always @(posedge clk) if (we) m[a] <= d; // write
  assign q = m[a]; // first
  always @(posedge clk)
    r <= m[a ^ 1]; // second
endmodule
""")
    (r,) = inventory(src, "--top", "offsets", "--workdir", root / "offsets_w").values()
    w, first, second = r["ports"]
    assert r["depth"] == 10 and all(p["src_kind"] == "access" and len(p["src"]) == 1 for p in r["ports"]), r
    assert at(w["src"][0], src, "// write") and {line_of(src, "// first"), line_of(src, "// second")} == {
        int(p["src"][0].split(":")[-2]) for p in (first, second)}, r


def mapped():
    src = write("mapped.prp", extra_text)
    lhd("synth", src, "--top", "top", "--set", f"synth.liberty={LIB}", "--set", "synth.memory=flops", "--set", "synth.timing=false",
        "--workdir", root / "mapped_w", "--emit-dir", f"lg:{root}/mapped_net", "-q")
    got = inventory(f"lg:{root}/mapped_net", "--top", "top")
    assert set(got) == {"mapped.top.left.cells", "mapped.top.right.cells", "mapped.top.few.regs"}, list(got)
    left = got["mapped.top.left.cells"]
    assert left["realization"] == "registers" and (left["depth"], left["width"]) == (16, 8), left
    assert (left["reads"], left["writes"], left["latency"]) == (3, 1, 0), left
    assert any(at(s, src, "// probe") for p in left["ports"] for s in p["src"]), left
    assert got["mapped.top.few.regs"]["reset"] == "sync", got


def macros():
    src = write("macro.v", macro_text)
    lib = write("cells.lib", Path(LIB).read_text() + sram_view)
    lhd("synth", src, "--top", "top", "--set", f"synth.liberty={lib}", "--set", "synth.timing=false",
        "--workdir", root / "macro_w", "--emit-dir", f"lg:{root}/macro_net", "-q")
    got = inventory(f"lg:{root}/macro_net", "--top", "top", "--set", f"synth.liberty={lib}")
    assert set(got) == {"top.first", "top.second"}, list(got)
    for r in got.values():
        assert (r["realization"], r["cell"], r["depth"], r["width"]) == ("bound-macro", "test_sram", 8, 5), r
        (port,) = r["ports"]
        assert port["kind"] == "rw" and port["address"]["net"] == "top.a" and port["rw_capable"], r
    # Nobody says what the cell holds: nothing is made up.
    for r in inventory(f"lg:{root}/macro_net", "--top", "top").values():
        assert r["realization"] == "unknown" and r["cell"] == "test_sram", r
        assert all(r[k] is None for k in ("depth", "width", "bits", "reads", "writes", "latency", "ports", "reset", "initial")), r


with ThreadPoolExecutor() as pool:
    for job in [pool.submit(check) for check in (bank, ports, verilog, arrays, indexed_reads, groups, contents, resets, copies, stubs, offsets, mapped, macros)]:
        job.result()
