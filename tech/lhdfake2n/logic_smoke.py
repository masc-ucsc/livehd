"""Prove the Verilog models, Liberty models and mapper results against independent RTL."""

import json
import os
import subprocess
import sys
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
base = Path("tech/lhdfake2n/base")
ref = root / "ref.v"
inst = root / "inst.v"
ports = "module ex(input [7:0] a, input cin, output parity, full, sum, carry, half, both);\n"
ref.write_text(
    ports
    + """
assign parity = ^a;
assign full = &a;
assign {carry,sum} = a[0] + a[1] + cin;
assign {both,half} = a[2] + a[3];
endmodule
"""
)
inst.write_text(
    ports
    + """
assign parity = ^a;
AND8 wide(.Y(full),.A(a[0]),.B(a[1]),.C(a[2]),.D(a[3]),.E(a[4]),.F(a[5]),.G(a[6]),.H(a[7]));
FA adder(.A(a[0]),.B(a[1]),.C(cin),.S(sum),.CO(carry));
HA halfadder(.A(a[2]),.B(a[3]),.S(half),.CO(both));
endmodule
"""
)


def run(label, *args):
    report = root / f"{label}.json"
    proc = subprocess.run(
        ["lhd/lhd", *args, "--workdir", root / label, "--result-json", report, "-q"],
        check=False,
        text=True,
        capture_output=True,
    )
    assert proc.returncode == 0, (
        label,
        proc.stderr[-1000:],
        report.read_text()[-1000:] if report.exists() else "",
    )
    return json.loads(report.read_text())


def prove(label, path, *options):
    result = run(
        label,
        "lec",
        "--impl",
        f"verilog:{path}",
        "--ref",
        f"verilog:{ref}",
        "--top",
        "ex",
        "--set",
        "formal.effort=proof",
        *options,
    )
    assert result["lec"]["verdict"] == "proven-full" and not result["lec"]["bounded"], (
        result["lec"]
    )


models = root / "models.v"
models.write_text((base / "cells.v").read_text() + inst.read_text())
prove("verilog", models)
run(
    "gensim",
    "pass",
    "liberty",
    "gensim",
    base / "cells.lib",
    "--emit-dir",
    f"lg:{root}/cells",
)
library = ["--lib", f"lg:{root}/cells"]
prove("liberty", inst, *library)
comb_sdc = root / "comb.sdc"
comb_sdc.write_text("""create_clock -name virtual -period 0.5
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
""")
for mapper in sys.argv[1:]:
    netlist = root / f"{mapper}.v"
    result = run(
        mapper,
        "synth",
        ref,
        "--top",
        "ex",
        "--set",
        f"synth.mapper={mapper}",
        "--set",
        f"synth.liberty={base}/cells.lib",
        "--set",
        f"synth.sdc={comb_sdc}",
        "--emit",
        f"verilog:{netlist}",
    )
    assert result["qor"]["sta"]["designs"][0]["max_delay"] > 0
    if mapper == "bsyn":
        assert any(phase["name"] == "pass.tmap.backsynth" for phase in result["phases"])
    prove(f"verify_{mapper}", netlist, *library)

# Import a multi-output master and a real clock sink without giving the reader
# behavioral RTL. A renamed library should time the same path.
delays = {}
for profile in ["base", "single", "mixed", "renamed"]:
    tech = base.parent / profile
    result = run(
        f"read_{profile}",
        "synth",
        tech / "lane.v",
        "--top",
        "lane",
        "--set",
        "compile.slang.liberty_cells=true",
        "--set",
        "synth.input_mapped=true",
        "--set",
        f"synth.liberty={tech}/cells.lib",
        "--set",
        "synth.rcx_rules=", "--set",
        f"synth.lef={tech}/tech.lef,{tech}/cells.lef",
        "--set",
        f"synth.sdc={tech}/lane.sdc",
        "--set",
        "synth.timing.engine=fast",
    )
    sta = result["qor"]["sta"]["designs"][0]
    assert not sta["unsupported"], sta["unsupported"]
    setup = sta["setup_summary"]
    assert setup["clock_periods_ps"] == {"clk": 500}, setup
    path = [step["pin"] for step in setup["worst_setup"]["path"]]
    assert path[0] == "d:K" and "b:S" in path and path[-1] == "sum", path
    delays[profile] = sta["max_delay"]
assert delays["mixed"] == delays["renamed"] > 0, delays

# ABC may complement state bits and restore polarity at the output. Check
# startup through the observable outputs as well as inspecting the DEF.
startup = root / "power.v"
startup.write_text("""module power(input clk, input [3:0] a, output reg [3:0] q);
initial q = 4'b1010;
always @(posedge clk) q <= a;
endmodule
""")
cells = base.parent / "tall/cells.lib"
run(
    "startup_models",
    "pass",
    "liberty",
    "gensim",
    cells,
    "--emit-dir",
    f"lg:{root}/startup_cells",
)
for mapper in sys.argv[1:]:
    impl = root / f"power_{mapper}.v"
    run(
        f"power_{mapper}",
        "synth",
        startup,
        "--top",
        "power",
        "--set",
        f"synth.mapper={mapper}",
        "--set",
        f"synth.liberty={cells}",
        "--set",
        f"synth.sdc={base}/lane.sdc",
        "--emit",
        f"verilog:{impl}",
    )
    result = run(
        f"startup_{mapper}",
        "lec",
        "--impl",
        f"verilog:{impl}",
        "--ref",
        f"verilog:{startup}",
        "--top",
        "power",
        "--set",
        "formal.effort=proof",
        "--lib",
        f"lg:{root}/startup_cells",
    )
    proof = result["lec"]
    assert proof["verdict"] == "proven-full" or (
        proof["verdict"] == "proven-bounded" and proof["bound"] >= 2
    ), proof
