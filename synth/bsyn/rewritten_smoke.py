# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Rewritten logic: a region keeps the cheapest of its forms, and the netlist is proven, repeatable and cached."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ["TEST_TMPDIR"])
lib = "tech/lhdfake2n/base/cells.lib"
rtl = root / "two.v"
# A sum, whose XORs an AND-only form loses, and products that share factors.
rtl.write_text("""module two(input clk, input [15:0] a, b, input [7:0] s, output reg [15:0] y, output reg [7:0] z);
  always @(posedge clk) begin
    y <= a + b;
    z[0] <= (s[0]&s[2]) | (s[0]&s[3]) | (s[1]&s[2]) | (s[1]&s[3]) | (s[4]&s[0]&s[5]);
    z[1] <= (a[0]&s[2]) | (a[0]&s[3]) | (a[1]&s[2]) | (a[1]&s[3]) | (a[4]&s[0]&s[5]&a[1]);
    z[2] <= (s[0]&~s[2]&s[6]) | (s[0]&s[3]&s[6]) | (s[1]&~s[2]&s[6]) | (s[1]&s[3]&s[6]) | (b[0]&~b[1]&b[2]) | (b[0]&b[1]&~b[2]);
    z[3] <= (b[0]&b[1]&b[2]) | (b[0]&b[1]&b[3]) | (b[4]&b[1]&b[2]) | (b[4]&b[1]&b[3]) | (b[5]&b[0]&b[1]);
    z[7:4] <= {4{s[7]}} & ((a[7:4] & {4{s[0]}}) | (b[7:4] & {4{~s[0]&s[1]}}) | (a[11:8] & {4{~s[0]&~s[1]&s[2]}})
                           | (b[11:8] & {4{~s[0]&~s[1]&~s[2]}}));
  end
endmodule
""")


def run(*args):
    proc = subprocess.run(["lhd/lhd", *args], capture_output=True, text=True)
    assert proc.returncode == 0, (args, proc.stderr[-1500:], proc.stdout[-1000:])
    return proc.stdout


def synth(period_ns, topology="rewritten", jobs=4, work=None, peephole=None):
    """The trials as (form, area, area of the best before it, kept), the netlist, and the regions mapped."""
    sdc, net, out, trace = root / "two.sdc", root / "net.v", root / "two.json", root / "trace.jsonl"
    sdc.write_text(f"""create_clock -name clk -period {period_ns} [get_ports clk]
set_input_delay -clock clk 0 [get_ports {{a* b* s*}}]
set_output_delay -clock clk 0 [all_outputs]
""")
    work = work or root / f"{topology}-{period_ns}-{jobs}"
    run("synth", rtl, "--top", "two", "--workdir", work, "--result-json", out, "--emit", f"verilog:{net}",
        "--emit", f"diagnostics:{trace}", "-d", "region-forms,peephole", "--set", f"synth.liberty={lib}", "--set", f"synth.sdc={sdc}",
        *(["--set", f"synth.tmap_peephole={peephole}"] if peephole else []),
        "--set", f"pass.bsyn.topology={topology}", "--set", "synth.backsynth.prove=true", "--set", f"lhd.jobs={jobs}")
    trials = []
    for row in map(json.loads, trace.read_text().splitlines()):
        if row["code"] == "region-forms":
            form, area, best, end = re.fullmatch(r"region \S+ (\S+) area (\S+) miss \S+ against \S+ area (\S+) miss \S+: (\S+)", row["message"]).groups()
            trials.append((form, float(area), float(best), end == "kept"))
    data = json.loads(out.read_text())
    wns = data["qor"]["sta"]["designs"][0]["wns"]
    assert (wns >= 0) == (period_ns == 10), wns
    return trials, net.read_bytes(), json.loads((work / "synth/qor.json").read_text())["incremental"]["misses"]


run("pass", "liberty", "gensim", lib, "--emit-dir", f"lg:{root}/cells", "--workdir", root / "lib")
for period in (10, 0.01):
    trials, net, misses = synth(period)
    forms = {form for form, *_ in trials}
    if period == 10:
        # All forms meet the budget, so area decides. None of those that only buy speed is tried.
        assert {"ands", "ripple", "clean"} <= forms and not {"shallow", "prefix", "sklansky"} & forms, trials
        assert all(kept == (area < best) for _, area, best, kept in trials), trials
        assert {kept for *_, kept in trials} == {True, False}, trials
    else:
        assert {"ands", "shallow"} <= forms, trials
    assert misses > 0
    work = root / f"rewritten-{period}-4"
    run("lec", "--ref", f"verilog:{rtl}", "--impl", f"lg:{work}/synth/net", "--lib", f"lg:{root}/cells", "--top", "two",
        "--set", "formal.effort=proof", "--workdir", root / f"proof-{period}", "--result-json", root / "proof.json")
    lec = json.loads((root / "proof.json").read_text())["lec"]
    assert lec["verdict"] == "proven-full" and not lec["bounded"], lec
    # A region from the cache keeps the form it was mapped with.
    assert synth(period, work=work)[1:] == (net, 0)
    assert synth(period, jobs=1)[1] == net
    assert not {"ands", "shallow"} & {form for form, *_ in synth(period, topology="mixed")[0]}

# Overlapping reductions give the compact trial a different subject. Only that trial uses the optional rewrite.
rtl.write_text("module two(input clk, input [15:0] a, b, input [7:0] s, output reg [7:0] z);\n"
               "always @(posedge clk) begin\n"
               + "".join(f"  z[{i}] <= &a[{i + 7}:0];\n" for i in range(8))
               + "end\nendmodule\n")
work = root / "compact"
for setting in ("true", "false"):
    trials, net, misses = synth(10, work=work, peephole=setting)
    assert misses > 0 and any(form == "compact" for form, *_ in trials), (setting, trials, misses)
    records = map(json.loads, (root / "trace.jsonl").read_text().splitlines())
    assert any(row["code"] == "peephole" for row in records) == (setting == "true"), setting
assert synth(10, work=work, peephole="false")[1:] == (net, 0)
