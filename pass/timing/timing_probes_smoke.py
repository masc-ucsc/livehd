# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare plain and compressed corners and check probe input diagnostics."""

import gzip
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = Path("tech/lhdfake2n/base/cells.lib")
packed = root / "clock's corner.lib.gz"
packed.write_bytes(gzip.compress(lib.read_bytes()))
rtl = root / "t.v"
rtl.write_text("module t(input clk, d, output reg q); always @(posedge clk) q <= d; endmodule\n")
mapped = root / "mapped"
subprocess.run(["lhd/lhd", "synth", rtl, "--top", "t", "--workdir", root / "work", "--set", f"synth.liberty={lib}",
                "--emit-dir", f"lg:{mapped}", "--result-json", root / "result.json"], check=True)


def probe(*args, expected=0):
    result = subprocess.run(args, capture_output=True, text=True)
    assert result.returncode == expected, (args, result.returncode, result.stderr)
    if expected:
        assert result.stderr, args
    return result.stdout.splitlines()


tables = "pass/timing/cell_types_probe"
timing = ["pass/timing/fast_timing_probe", "--lg", mapped, "--top", "t", "--clock-port", "clk", "--corner"]
scores = []
for path in (lib, packed):
    corner = f"nominal={path}"
    types, = (line for line in probe(tables, corner) if line.startswith("types "))
    setup, = (line for line in probe(*timing, corner, "--period-ps", "1000") if line.startswith("setup: wns "))
    scores.append((types, setup))
assert scores[0] == scores[1], scores

probe(tables, "nominal=", expected=2)
probe(*timing, "nominal=", "--period-ps", "1000", expected=2)
probe(*timing, f"nominal={lib}", "--period-ps", "1e400", expected=2)
report = root / "bad.json"
report.write_text('{"designs":[{"endpoints":[{}]}]}')
probe(*timing, f"nominal={lib}", "--period-ps", "1000", "--opentimer-json", report, expected=2)
