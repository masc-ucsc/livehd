# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Publish the measured graph once. Parallelism must not change the winner or consume extra timer calls."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "inou/lefdef/tests/data/sky130hd.lib"
sdc = root / "m.sdc"
sdc.write_text("""create_clock -name clk -period 0.1 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {a* b*}]
set_output_delay -clock clk 0 [all_outputs]
""")


def run(*args):
    proc = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert proc.returncode == 0, (args, proc.stderr[-1500:], proc.stdout[-1000:])
    return proc.stdout


def synth(rtl, jobs, calls=80, warm=False, target=None):
    work = root / f"{rtl.stem}-{jobs}-{calls}-{target}"
    out = root / "result.json"
    log = run("synth", rtl, "--top", "m", "--workdir", work, "--stats", "--result-json", out,
              "--emit", f"verilog:{root}/m.v", f"--bench={root}/trace.json", "--set", f"lhd.jobs={jobs}",
              "--set", "synth.mapper=bsyn", "--set", f"synth.sdc={sdc}", "--set", f"synth.liberty={lib}",
              "--set", "synth.backsynth.rounds=0", "--set", f"synth.backsynth.calls={calls}",
              *(["--set", f"lhd.ram_budget_gb={target}"] if target else []))
    assert "PROGRESS pass.abc" not in log, log
    data = json.loads(out.read_text())
    phases = [row["name"] for row in data["phases"]]
    choice, = [s for s in data["recipe"] if s.startswith("synth.covers.tried=")]
    b = data["qor"]["bsyn"]
    assert b["calls"] <= calls
    assert phases.count("pass.tmap.publish_cover") == int(not choice.endswith(".kept=base")), (choice, phases)
    assert sum(s.startswith("synth.tmap.size.") for s in data["recipe"]) == 1
    assert not list((work / "synth/cover").glob("*/net"))
    report = json.loads((work / "synth/qor.json").read_text())
    if warm:
        assert report["incremental"]["misses"] == 0, report["incremental"]
    elif calls == 80:
        assert not choice.endswith(".kept=base"), log
        assert report["incremental"]["misses"] > 0  # the actual trial, not a second pass over its cache
        # A busy or small test host can admit fewer jobs than requested.
        groups = [(int(n), int(k)) for n, k in re.findall(r"cover group: (\d+) requested, (\d+) simultaneous", log)]
        assert bool(groups) == (jobs > 1), (groups, log)
        assert all(1 <= k <= n <= jobs for n, k in groups), groups
        assert phases.count("pass.tmap.covers") == sum(k > 1 for _, k in groups), (phases, groups)
        if target:
            assert all(k == 1 for _, k in groups), groups
        assert "0 replay only" in log, log
    return choice, b["seed"], b["selected"], b["cover_calls"], (root / "m.v").read_bytes()


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
for key, body in (
    ("sum", "input [10:0] a,b, output reg [10:0] y); always @(posedge clk) y<=a+b;"),  # not wide enough for its own color
    ("mul", "input [2:0] a,b, output reg y); wire [5:0] p=a*b; always @(posedge clk) y<=p[2];"),
):
    rtl = root / f"{key}.v"
    rtl.write_text(f"module m(input clk, {body} endmodule\n")
    expected = synth(rtl, 1)
    assert synth(rtl, 4, target=1 / 1024) == expected  # 1 MiB
    assert synth(rtl, 4) == expected
    # Unchanged, the covers that lost are not mapped again: fewer trials and timer calls, the same winner and netlist.
    again = synth(rtl, 4, warm=True)
    (n0, k0), (n1, k1) = (re.fullmatch(r"synth\.covers\.tried=(\d+)\.kept=(\S+)", r[0]).groups() for r in (expected, again))
    assert int(n1) < int(n0) and k0 == k1, (expected[0], again[0])
    assert again[3] < expected[3] and again[1:3] == expected[1:3] and again[4] == expected[4], (expected[:4], again[:4])
    work = root / f"{key}-4-80-None"
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
        "--top", "m", "--set", "formal.effort=proof", "--workdir", root / f"proof-{key}", "--result-json", root / "proof.json")
    proof = json.loads((root / "proof.json").read_text())["lec"]
    assert proof["verdict"] == "proven-full" and not proof["bounded"], proof
    assert synth(rtl, 1, calls=8) == synth(rtl, 4, calls=8)
