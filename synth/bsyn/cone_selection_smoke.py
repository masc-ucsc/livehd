# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check critical region selection, assembly, sizing reuse and warm publication."""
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


def design(name, expression, other="a2<<b2[3:0]", bits=20):
    rtl = root / (name + ".v")
    rtl.write_text(f"""module m(input clk, input [{bits - 1}:0] a,b, input [7:0] a1,b1, input [15:0] a2,b2,
                  output reg [{bits - 1}:0] y, output reg [7:0] z, output reg [15:0] w);
      always @(posedge clk) begin y<={expression}; z<=a1+b1; w<={other}; end
    endmodule
    """)
    return rtl


def synth(rtl, mode="auto", *opts, rounds=0, trees="true"):
    work = root / (rtl.stem + "-" + mode)
    result = work / "r.json"
    log = run("synth", rtl, "--top", "m", "--stats", "--workdir", work, "--result-json", result,
              "--emit", f"verilog:{work}/m.v", "--set", "synth.mapper=bsyn", "--set", f"synth.backsynth.virtual_buffers={trees}",
              "--set", f"synth.sdc={sdc}", "--set", f"synth.liberty={lib}", "--set", f"synth.covers={mode}",
              "--set", f"synth.backsynth.rounds={rounds}", *(x for flag in opts for x in ("--set", flag)))
    data = json.loads(result.read_text())
    if mode == "auto":
        # A run that goes on from the last one maps the cover of that one, and selects regions only when the design got slower.
        assert ("critical cones:" in log) != resumed(log) and "cover group:" not in log, log
        assert all(p["name"] != "pass.tmap.covers" for p in data["phases"])
    incr = json.loads((work / "synth/qor.json").read_text())["incremental"]
    return log, incr, (work / "m.v").read_bytes()


def resumed(log):
    return "covers: 1 mapped and sized, " in log and "backward cover " not in log


add = design("add", "a+b", bits=24)
# Sizes depend on the clock. A cover reuses the ones of the other regions while the design works towards the same clock.
one_clock = "synth.backsynth.aim=requested"
# Only the wide sum has a deadline here, so the last measured round has nothing else to map.
original = sdc.read_text()
sdc.write_text(original + "set_false_path -from [get_ports {a1* b1* a2* b2*}]\n")
log, cold, net = synth(add, "auto", one_clock)
assert re.search(r"critical cones: 1/\d+ regions, 1 prefix, 0 reverse", log), log
assert re.search(r"cones_due\d* kept", log) and cold["misses"] == 1 and cold["hits"] > 0, (cold, log)
assert re.search(r"sizing scope: [1-9]\d* reused", log), log
log, warm, again = synth(add, "auto", one_clock)
assert resumed(log) and warm["misses"] == 0 and net == again, (log, warm)
run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
run("lec", "--ref", f"verilog:{add}", "--impl", f"lg:{root}/add-auto/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "m", "--set", "formal.effort=proof", "--workdir", root / "proof", "--result-json", root / "proof.json")
proof = json.loads((root / "proof.json").read_text())["lec"]
assert proof["verdict"] == "proven-full" and not proof["bounded"], proof

# The critical regions are mapped against measured times from the clock edge, unless the option is off.
target = design("target", "a+b+a1", "a2+b2+b1")
sdc.write_text(original + "set_input_delay -clock clk 0.1 [get_ports {a2* b2*}]\n")
log, _, _ = synth(target)
assert "backward cover cones_due " in log and "backward cover cones " not in log, log
log, _, _ = synth(target, "auto", "synth.backsynth.cone_target=0")
assert "cones_due" not in log and "backward cover cones " in log, log
sdc.write_text(original)
# A design with the default trees, whichever cover it keeps, is the source's.
log, _, _ = synth(design("trees", "a+b+a1", "a2+b2+b1"), trees="auto")
assert "synth.fanout.realized " in log, log
run("lec", "--ref", f"verilog:{root}/trees.v", "--impl", f"lg:{root}/trees-auto/synth/net", "--lib", f"lg:{root}/cells",
    "--top", "m", "--set", "formal.effort=proof", "--workdir", root / "proof_trees", "--result-json", root / "proof.json")
proof = json.loads((root / "proof.json").read_text())["lec"]
assert proof["verdict"] == "proven-full" and not proof["bounded"], proof

# The same workdir and RTL with a different late input must choose a different
# operation, even when all of the independent baseline bodies are cache hits.
original = sdc.read_text()
sdc.write_text(original + "set_input_delay -clock clk 2 [get_ports {a2* b2*}]\n")
log, _, shifted = synth(add)
# The shift shares its color with the small adder next to it.
assert "1 prefix, 1 reverse" in log and shifted != net, log
sdc.write_text(original)
log, _, _ = synth(add)
assert "1 prefix, 0 reverse" in log, log

# Pin the seed to compare the same local rounds on both runs. An automatic
# search can omit a losing whole-design cover on replay (checked below).
rounds = design("rounds", "a+b+a1", "a2+b2+b1")
sdc.write_text(original + "set_input_delay -clock clk 0.1 [get_ports {a2* b2*}]\n")
covers = []
for _ in range(2):
    log, warm, net = synth(rounds, "auto", "synth.backsynth.seed=balanced", "synth.ware.direct=false", "synth.timing.window_percent=1",
                           "synth.backsynth.cone_target=0")
    covers.append((re.search("covers: .*cones_round2 kept.*", log)[0], net))
assert warm["misses"] == 0 and covers[0] == covers[1], covers
# Widening the window in the same workdir selects both prefixes in one round.
covers = []
for _ in range(2):
    log, warm, net = synth(rounds, "auto", "synth.backsynth.seed=balanced", "synth.ware.direct=false", "synth.backsynth.cone_target=0")
    assert "2 prefix" in log and "cones_round2" not in log, log
    covers.append((re.search("covers: .*cones kept.*", log)[0], net))
assert warm["misses"] == 0 and covers[0] == covers[1], covers
sdc.write_text(original)

# A cover that lost is not mapped again while the winner still reaches the recorded result, nor when it would lose against
# a winner that got worse. The record is the design's and the constraints': other ones search again.
tried = lambda log: re.search(r"covers: (\d+) mapped and sized, (\S+) kept", log).groups()
memo = root / "loser-auto/synth/cover_choice.json"
loser = design("loser", "a+b", bits=24)
log, _, net = synth(loser, "auto", "synth.ware.direct=auto")
first = tried(log)
lost = json.loads(memo.read_text())["lost"]
assert lost and "lost the recorded search" not in log, (lost, log)
assert "native" in lost and "backward cover native " in log, (lost, log)
log, warm, again = synth(loser, "auto", "synth.ware.direct=auto")
assert resumed(log) and warm["misses"] == 0 and net == again, log
assert int(tried(log)[0]) < int(first[0]) and tried(log)[1] == first[1], (first, log)
# The winner no longer reaches the record: a cover that lost by far stays out, one that would beat it now is mapped, and
# the record says what that one reached.
for native_wins in (False, True):
    record = json.loads(memo.read_text())
    assert record["lost"] == lost and "native" in lost, record
    record["delay_ps"] *= 0.5
    if native_wins:
        delay, area = lost["native"][0]
        record["lost"]["native"] = [[0.5 * delay, area]]
    memo.write_text(json.dumps(record))
    log, _, again = synth(loser, "auto", "synth.ware.direct=auto")
    assert "backward cover cones_due" in log and ("backward cover native " in log) == native_wins and net == again, log
    assert native_wins or f"covers: {len(lost)} lost the recorded search, 0 tried again" in log or "ware" in lost, log
assert json.loads(memo.read_text())["lost"] == lost, memo.read_text()

log, _, _ = synth(add, "full")
assert "critical cones:" not in log and "backward cover reverse" in log
log, _, _ = synth(add, "auto", "synth.adder=rca")
assert "0 prefix" in log and "0 reverse" in log, log

mac = design("mac", "a[7:0]*b[7:0]+a")
log, _, _ = synth(mac)
assert "1 prefix" in log and "backward cover cones_due " in log, log

# An edit of the critical color changes its name, its choice and its arrivals. The journal is the design's: the other
# colors keep their edits and slacks, and only the edited one is searched again.
journal = root / "edit-auto/bsyn_cache/backsynth"
scopes = []
for expression in ("a+b+{b[9:0],a[19:10]}", "a+b+{b[8:0],a[19:9]}"):
    log, _, _ = synth(design("edit", expression), "auto", "synth.backsynth.cone_target=0", rounds=1)
    assert "1 prefix" in log and "cones kept" in log, log
    bsyn = json.loads((root / "edit-auto/r.json").read_text())["qor"]["bsyn"]
    scopes.append((bsyn["open_colors"], bsyn["colors"]))
assert len(list(journal.glob("*.regions"))) == 1, list(journal.iterdir())
assert scopes[0] == (0, 0) and 0 < scopes[1][0] < scopes[1][1], scopes
