# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Publish the measured graph once. Parallelism must not change the winner or consume extra timer calls."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
sdc = root / "m.sdc"
fast_period_ns = 0.01
guard_period_ns = 0.25
sdc.write_text(f"""create_clock -name clk -period {fast_period_ns} [get_ports clk]
set_input_delay -clock clk 0 [get_ports {{a* b*}}]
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
    ("sum", "input [8:0] a,b, output reg [8:0] y); always @(posedge clk) y<=a+b+1;"),  # not wide enough for its own color
    ("mul", "input [4:0] a,b, output reg y); wire [9:0] p=a*b; always @(posedge clk) y<=p[4];"),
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


# The same control cone with two deadlines. In a named workdir automatic
# replay must not bring delay edits into a relaxed cover, or the reverse.
rtl = root / "control.v"
rtl.write_text("""module m(input clk, input [15:0] a, b, output reg [15:0] y);
  always @(posedge clk) y <= (a[0] ? b : a) ^ {16{b[1] & a[2]}};
endmodule
""")


def control(period, jobs, *settings):
    clock = root / f"control-{period}.sdc"
    clock.write_text(sdc.read_text().replace(f"-period {fast_period_ns} ", f"-period {period} "))
    out = root / "control.json"
    work = root / "control"
    log = run("synth", rtl, "--top", "m", "--workdir", work, "--stats", "--result-json", out,
              "--set", "synth.mapper=bsyn", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={clock}",
              "--set", "synth.fanout.max=4", "--set", "synth.fanout.audit=true", "--set", f"lhd.jobs={jobs}",
              "--set", "synth.backsynth.prove=true", *settings)
    data = json.loads(out.read_text())
    score = data["qor"]["bsyn"]
    assert json.loads((work / "synth/fanout.json").read_text())["checked"]["over"] == 0
    if period == 100 and not settings:
        assert "synth.backsynth.objective=area" in data["recipe"], log
        assert score["windows"] == score["commits"] == score["replayed"] == 0, score
        assert score["selected"]["cell_area"] <= score["baseline"]["cell_area"] + 1e-6
        assert data["qor"]["sta"]["designs"][0]["setup_summary"]["worst_setup"]["slack_ps"] > 0
    else:
        assert "synth.backsynth.objective=area" not in data["recipe"], log
        if period == guard_period_ns:
            # Plenty of relative slack, but less than 64 inverter delays.
            assert score["baseline"]["wns_ps"] > 0.6 * period * 1000 and score["windows"] > 0, score
    return data["qor"]["sta"]["designs"][0]["area"]


control(fast_period_ns, 1)
fast = control(guard_period_ns, 1)
small = control(100, 1)
assert small < fast, (small, fast)
assert control(100, 4) == small
control(100, 1, "--set", "synth.backsynth.rounds=1")
assert control(100, 1) == small
run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{root}/control/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "m", "--set", "formal.effort=proof", "--workdir", root / "proof-control", "--result-json", root / "proof.json")
proof = json.loads((root / "proof.json").read_text())["lec"]
assert proof["verdict"] == "proven-full" and not proof["bounded"], proof
