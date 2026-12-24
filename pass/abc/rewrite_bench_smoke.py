# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Save the logic of the regions of a small design and compare the optimizers on it."""

import csv
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
bench = Path("pass/abc/rewrite_bench")
lib = Path("tech/lhdfake2n/base/cells.lib")
rtl = root / "select.v"
rtl.write_text("""module select(input clk, input [3:0] s, input [7:0] a, b, c, input en, output reg [7:0] y, output reg p, less,
                     output reg [15:0] count);
  reg [7:0] held;
  wire [7:0] v = s == 4'd3 ? a : s == 4'd5 ? b : s[3] ? (a & c) | (b & c) : held;
  always @(posedge clk) begin
    if (en) held <= a ^ {8{s[0]}};
    y <= (v & {8{en}}) | (v & c);
    p <= ^v;
    less <= (a < b) | (s == 4'd7 && a[3:0] < c[3:0]);
    if (en) count <= count + 16'd1;
  end
endmodule
""")
logic = root / "logic"
logic.mkdir()
subprocess.run(["lhd/lhd", "synth", rtl, "--top", "select", "--workdir", root / "work",
                "--set", f"synth.liberty={lib}", "--set", "lhd.incremental=false"],
               check=True, env={**os.environ, "LHD_SYNTH_LOGIC_DIR": str(logic)})
regions = sorted(logic.glob("*.blif"))
assert regions, "no region logic was saved"

table = root / "rows.csv"
subprocess.run([bench, "--jobs", "2", "--csv", table, lib, *regions], check=True)
rows = list(csv.DictReader(table.open()))
methods = {r["method"] for r in rows}
assert methods == {"none", "sweep", "own", "shallow", "dc2", "dch"} and len(rows) == len(methods) * len(regions), rows
assert all(r["proof"] == "proven" for r in rows), rows
total = {m: sum(int(r["ands"]) for r in rows if r["method"] == m) for m in methods}
assert max(total["own"], total["dc2"], total["dch"]) < total["none"], total
assert total["own"] <= 1.03 * total["dc2"], total
by_region = {(r["region"], r["method"]): r for r in rows}
for region in {r["region"] for r in rows}:
    start, shallow = by_region[region, "none"], by_region[region, "shallow"]
    assert int(shallow["levels"]) <= int(start["levels"]) and int(shallow["ands"]) <= int(start["ands"]), (start, shallow)
# One cover asks for area alone and the other one for speed. Both are heuristics, so only the totals are ordered.
for form in ("alone", "mixed"):
    small, fast = ([sum(float(r[f"{form}_{goal}_{unit}"]) for r in rows) for unit in ("area", "delay")]
                   for goal in ("area", "fastest"))
    assert 0 < small[0] < fast[0] and 0 < fast[1] < small[1], (form, small, fast)

# A file that is no network is an error, not an empty table.
broken = root / "broken.blif"
broken.write_text(".model broken\n.inputs a\n.outputs y\n.names a missing y\n11 1\n.end\n")
failed = subprocess.run([bench, lib, broken], capture_output=True, text=True)
assert failed.returncode and "broken.blif" in failed.stderr, (failed.stdout, failed.stderr)

# The unchanged graph is always the denominator, even if absent or requested last.
factor = root / 'factor,"common".blif'
factor.write_text(""".model factor
.inputs a b c
.outputs z
.names a b p
11 1
.names a c q
11 1
.names p q z
10 1
01 1
11 1
.end
""")
for extra in ([], ["--method", "none"]):
    result = subprocess.run([bench, "--method", "own", *extra, "--csv", table, lib, factor],
                            check=True, capture_output=True, text=True)
    ratios = {line.split()[0]: float(line.split()[2]) for line in result.stdout.splitlines()[1:]}
    assert ratios == ({"own": 0.6667, "none": 1.0} if extra else {"own": 0.6667}), ratios
    with table.open() as stream:
        assert [r["region"] for r in csv.DictReader(stream)] == [factor.stem] * len(ratios)

empty = root / "empty.blif"
empty.write_text(".model empty\n.inputs a\n.outputs\n.end\n")
for args, expected in (
    ([empty], "empty.blif"),
    (["--jobs", "nan", factor], "--jobs"),
    (["--period", "nan", factor], "nan"),
    (["--csv", root / "missing" / "rows.csv", factor], "rows.csv"),
):
    failed = subprocess.run([bench, "--method", "none", lib, *args], capture_output=True, text=True)
    assert failed.returncode == 1 and expected in failed.stderr, (failed.returncode, failed.stderr)
