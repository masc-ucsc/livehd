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
topology = {"mul_xag": "xag"}  # the others keep the default
fast_period_ns = 0.01
guard_period_ns = 0.056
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
              *(["--set", f"pass.bsyn.topology={topology[rtl.stem]}"] if rtl.stem in topology else []),
              *(["--set", f"lhd.ram_budget_gb={target}"] if target else []))
    assert "PROGRESS pass.abc" not in log, log
    data = json.loads(out.read_text())
    phases = [row["name"] for row in data["phases"]]
    choice, = [s for s in data["recipe"] if s.startswith("synth.covers.tried=")]
    b = data["qor"]["bsyn"]
    assert b["calls"] <= calls
    assert phases.count("pass.tmap.publish_cover") == int(not choice.endswith(".kept=base")), (choice, phases)
    assert sum(s.startswith("synth.tmap.size.up=") for s in data["recipe"]) == 1
    # Covers that compete are sized along their worst paths. The one that stays gets the rest of its sizes once.
    assert sum(s.startswith("synth.tmap.size.chosen.") for s in data["recipe"]) <= 1
    assert not list((work / "synth/cover").glob("*/net"))
    report = json.loads((work / "synth/qor.json").read_text())
    if warm:
        assert report["incremental"]["misses"] == 0, report["incremental"]
    elif calls == 80:
        # One gate for each bit keeps its baseline: no cover is better. The
        # others exercise publication of a winning challenger.
        assert choice.endswith(".kept=base") == (rtl.stem == "gate"), (rtl.stem, choice, log)
        assert report["incremental"]["misses"] > 0  # the actual trial, not a second pass over its cache
        # A busy or small test host can admit fewer jobs than requested.
        groups = [(int(n), int(k)) for n, k in re.findall(r"cover group: (\d+) requested, (\d+) simultaneous", log)]
        assert bool(groups) == (jobs > 1), (groups, log)
        assert all(1 <= k <= n <= jobs for n, k in groups), groups
        assert phases.count("pass.tmap.covers") == sum(k > 1 for _, k in groups), (phases, groups)
        if target:
            assert all(k == 1 for _, k in groups), groups
        # Only a measured round that ends in the cover of the round before it reuses all sizes.
        rounds = re.findall(r"backward cover cones_due\d* (WNS \S+ ps TNS \S+ ps area \S+)", log)
        repeats = sum(before == after for before, after in zip(rounds, rounds[1:]))
        assert f" {repeats} replay only" in log, log
    return choice, b["seed"], b["selected"], b["cover_calls"], (root / "m.v").read_bytes()


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
# The two multiplier flows are independent of the carry, publication and replay checks.
shard, shards = int(os.environ.get("TEST_SHARD_INDEX", 0)), int(os.environ.get("TEST_TOTAL_SHARDS", 1))
if shards > 1:
    Path(os.environ["TEST_SHARD_STATUS_FILE"]).touch()

def multiplier(bit):  # a bit whose baseline cover is not the best one
    return f"input [5:0] a,b, output reg y); wire [11:0] p=a*b; always @(posedge clk) y<=p[{bit}];"


for key, body in (
    ("gate", "input [9:0] a,b, output reg [9:0] y); always @(posedge clk) y<=a^b;"),
    ("sum", "input [8:0] a,b, output reg [8:0] y); always @(posedge clk) y<=a+b;"),  # not wide enough for its own color
    ("carry", "input [8:0] a,b, output reg [8:0] y); always @(posedge clk) y<=a+b+1;"),
    ("mul", multiplier(7)),
    ("mul_xag", multiplier(8)),
):
    if int(key.startswith("mul")) % shards != shard:
        continue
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


if shard != 0:
    raise SystemExit(0)

# A measured round may change the carry network, but only a balanced seed may also try clean.
for seed in ("balanced", "clean"):
    diagnostics = root / f"{seed}.jsonl"
    log = run("synth", root / "sum.v", "--top", "m", "--workdir", root / seed, "--stats",
              "--set", "synth.mapper=bsyn", "--set", f"synth.sdc={sdc}", "--set", f"synth.liberty={lib}",
              "--set", f"synth.backsynth.seed={seed}", "--set", "synth.backsynth.rounds=0",
              "--set", "synth.ware.direct=false", "--set", "synth.backsynth.virtual_buffers=true",
              "--emit", f"diagnostics:{diagnostics}", "-d", "region-forms")
    assert "backward cover cones_due " in log, log
    records = (json.loads(line) for line in diagnostics.read_text().splitlines())
    forms = {row["message"].split()[2] for row in records if row["pass"] == "pass.tmap" and row["code"] == "region-forms"}
    assert "prefix" in forms and ("clean" in forms) == (seed == "balanced"), (seed, forms)


# The pass-through sets WNS independently of the adder. A second mapping used to
# mistake the trial's empty port record for placement feedback and change the
# adder from 159 to 208 cells while WNS, TNS and virtual buffers stayed identical.
rtl = root / "publication.v"
rtl.write_text("""module m(input clk, input c, output z, input [31:0] a,b, output reg [31:0] y);
  always @(posedge clk) y <= a+b;
  assign z = c;
endmodule
""")
clock = root / "publication.sdc"
# At each period the generated adder wins, with 10 ps left on the pass-through. The best cover without it is published
# for the search, unless that one is the baseline (the native seed).
for name, mode, period in (("pairs", "synth.tmap_pairs=true", 0.10), ("native", "synth.backsynth.seed=native", 0.26)):
    clock.write_text(f"""create_clock -name clk -period {period} [get_ports clk]
set_input_delay -clock clk 0 [all_inputs]
set_output_delay -clock clk 0 [all_outputs]
set_output_delay -clock clk {period - 0.01:.2f} [get_ports z]
""")
    work = root / name
    result = root / "publication.json"
    net = root / "publication.vout"
    previous = None
    for _ in range(2):
        log = run("synth", rtl, "--top", "m", "--workdir", work, "--stats", "--result-json", result,
                  "--emit", f"verilog:{net}", "--set", "synth.mapper=bsyn", "--set", f"synth.liberty={lib}",
                  "--set", f"synth.sdc={clock}", "--set", "synth.wire_rc=0,0.3", "--set", mode)
        data = json.loads(result.read_text())
        choice, = [s for s in data["recipe"] if s.startswith("synth.covers.tried=")]
        match = re.fullmatch(r"synth\.covers\.tried=(\d+)\.kept=ware\d*", choice)
        assert match, log
        # The covers, the base among them, and the other mappings of the whole design before them.
        trials = int(match[1]) + len(re.findall(r"mapping \d+: area", log))
        phases = [p["name"] for p in data["phases"]]
        assert phases.count("pass.tmap.publish_cover") == int(name == "pairs") and phases.count("pass.bsyn") == trials, log
        if name == "pairs":
            assert phases.count("pass.tmap.pairs") == trials, phases
            assert sum(s.startswith("synth.tmap.pairs.") for s in data["recipe"]) == 1
        seed = data["qor"]["bsyn"]["seed"]
        assert seed["wns_ps"] == 10 and seed["tns_ps"] == 0 and seed["virtual_buffers"] == 0, seed
        current = seed, net.read_bytes()
        assert previous is None or previous == current, log
        previous = current
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells",
        "--top", "m", "--set", "formal.effort=proof", "--workdir", work / "proof", "--result-json", root / "proof.json")
    proof = json.loads((root / "proof.json").read_text())["lec"]
    assert proof["verdict"] == "proven-full" and not proof["bounded"], proof


# The same control cone with two deadlines. In a named workdir automatic
# replay must not bring delay edits into a relaxed cover, or the reverse.
rtl = root / "control.v"
rtl.write_text("""module m(input clk, input [15:0] a, b, output reg [15:0] y);
  always @(posedge clk) y <= (a[0] ? b : a) ^ {16{&b[9:1] | (a[9:2] == b[15:8])}};
endmodule
""")


def control(period, jobs, *settings, workdir="control"):
    clock = root / f"control-{period}.sdc"
    clock.write_text(sdc.read_text().replace(f"-period {fast_period_ns} ", f"-period {period} "))
    out = root / "control.json"
    work = root / workdir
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
            # The clock is met, but with less than the guard band to spare.
            assert 0 < score["baseline"]["wns_ps"] < 0.1 * period * 1000 and score["windows"] > 0, score
    return data["qor"]["sta"]["designs"][0]["area"]


control(fast_period_ns, 1)
fast = control(guard_period_ns, 1)
small = control(100, 1)
assert small < fast, (small, fast)
assert control(100, 1, workdir="relaxed") == small
assert control(100, 4) == small
control(100, 1, "--set", "synth.backsynth.rounds=1")
control(100, 1, "--set", "synth.backsynth.seed=balanced")
assert control(100, 1) == small
run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{root}/control/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "m", "--set", "formal.effort=proof", "--workdir", root / "proof-control", "--result-json", root / "proof.json")
proof = json.loads((root / "proof.json").read_text())["lec"]
assert proof["verdict"] == "proven-full" and not proof["bounded"], proof
