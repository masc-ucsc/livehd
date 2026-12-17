# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove memory mappings and check source attributes against run-wide choices."""

import subprocess

from compare import source
from generator_fixture import check, root

# The frontend keeps these two output registers outside the asynchronous
# memory. Require the direct bank and prove the extra cycle of latency.
sync = source("rf", 4).replace("output [3:0] y,z", "output reg [3:0] y,z")
sync = sync.replace("assign y=data[b];", "always @(posedge clk) y<=data[b];")
sync = sync.replace("assign z=data[c];", "always @(posedge clk) z<=data[c];")
check("bsyn", "rf", "register-file-onehot1", rtl=sync)

# Two independent half-word write ports cannot share a whole-word enable.
masked = source("rf", 4).replace("if(we) data[a]<=d;",
                                 "begin if(we) data[a][1:0]<=d[1:0]; if(d[0]) data[a][3:2]<=d[3:2]; end")
check("bsyn", "rf", "register-file-onehot1", rtl=masked)

# A source attribute decides for its own block and wins over synth.ware.direct.
for mapper in ("usyn", "bsyn"):
    for pin, option, expected in (("false", "synth.ware.direct=smallest", "fallback"),
                                  ("fastest", "synth.ware.direct=false", "register-file-onehot1"),
                                  ("auto", "synth.ware.direct=false", "register-file-onehot1")):
        pinned = source("rf", 4).replace("  reg [3:0] data", f'  (* \\synth.ware.direct = "{pin}" *) reg [3:0] data')
        check(mapper, "rf", expected, option, rtl=pinned)
    check(mapper, "add", "parallel-add-kogge_stone", "synth.ware.direct=fastest")
rtl = root / "invalid.v"
rtl.write_text(source("add", 4))
refused = subprocess.run(["lhd/lhd", "synth", rtl, "--top", "m", "--set", "synth.ware.direct=true"],
                         capture_output=True, text=True)
assert refused.returncode and "smallest" in refused.stdout + refused.stderr, refused.stdout[-600:]
