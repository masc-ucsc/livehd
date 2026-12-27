#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A larger clock buffer wins on the gated clock. Reusing the same workdir must honor changing LEF metadata."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
rtl = root / "bank.v"
rtl.write_text("""module bank(input clk, en, shared, input [15:0] d, output reg [15:0] q);
  always @(posedge clk) if (en) q <= d ^ {16{shared}};
endmodule
""")
text = Path("lhd/tests/abc_icg_q.lib").read_text()
buffer = text[text.index("  cell(BUFx1)"):text.index("  cell(NAND2x1)")].replace("BUFx1", "Pulse").replace("area : 2", "area : 4")
lib = root / "bank.lib"
lef = root / "bank.lef"

for mapper in ("bsyn", "abc"):
    work = root / mapper
    for mark in ("liberty", "signal", "clock", "signal"):
        driver = buffer.replace("area :", "is_clock_cell : true; area :") if mark == "liberty" else buffer
        content = text[:text.rfind("}")] + driver + "}\n"
        # For LEF-only changes leave the Liberty file's modification time unchanged as well.
        if not lib.exists() or lib.read_text() != content:
            lib.write_text(content)
        use = "CLOCK" if mark == "clock" else "SIGNAL"
        lef.write_text(f"""VERSION 5.8 ;
MACRO Pulse
  CLASS CORE ;
  SIZE 1 BY 1 ;
  PIN A DIRECTION INPUT ; USE {use} ; END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; END Y
END Pulse
END LIBRARY
""")
        settings = [f"synth.liberty={lib}", f"synth.lef={lef}", "synth.rcx_rules=", f"synth.mapper={mapper}",
                    "synth.covers=false", "synth.timing=false", "synth.fanout.max=4", "synth.fanout.clock_max=4", "synth.fanout.audit=true"]
        subprocess.run(["lhd/lhd", "synth", str(rtl), "--top", "bank", "--workdir", str(work), "-q",
                        "--emit", f"verilog:{work}/out.v", *[a for opt in settings for a in ("--set", opt)]], check=True)
        audit = json.loads((work / "synth/fanout.json").read_text())
        assert audit["checked"]["over"] == audit["unresolved"] == audit["multiple_driver"] == 0, audit
        stages = [n for n in audit["nets"] if n["kind"] == "buffer"]
        expected = "BUFx1" if mark == "signal" else "Pulse"
        assert {n["type"] for n in stages if n["role"] == "clock"} == {expected}, (mapper, mark, stages)
        assert {n["type"] for n in stages if n["role"] == "data"} == {"BUFx1"}, (mapper, mark, stages)
