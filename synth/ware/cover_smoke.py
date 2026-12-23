# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove the default cover search and check reuse after a source edit."""

import json
import re

from compare import prove, run, source
from generator_fixture import lib, root

# Force a setup miss. The physical candidate must be offered to the same
# cover timer as ordinary recipes. Verify the graph that actually won.

auto = root / "auto"
auto.mkdir()
rtl = auto / "m.v"
rtl.write_text(source("add", 4))
sdc = auto / "m.sdc"
sdc.write_text("""create_clock -name clk -period 0.1 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {a* b*}]
set_output_delay -clock clk 0 [all_outputs]
""")
log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", auto / "work", "--set", f"synth.liberty={lib}",
           "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn",
           "--stats", "-d", "ware-direct"])
assert "paired-add" in log, log[-800:]
prove("lhd/lhd", root, lib, rtl, auto / "work")

# The budget fits one generated cover. A memory-only design must spend it on the bank.
bank = root / "bank"
bank.mkdir()
rtl = bank / "m.v"
rtl.write_text(source("rf", 4))
sdc = bank / "m.sdc"
sdc.write_text("""create_clock -name clk -period 50 [get_ports clk]
set_input_delay -clock clk 0 [all_inputs]
set_output_delay -clock clk 0 [all_outputs]
""")
log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", bank / "work", "--set", f"synth.liberty={lib}",
           "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn", "--set", "synth.memory=flops",
           "--set", "synth.backsynth.calls=9", "--stats", "-d", "ware-direct",
           "--result-json", bank / "report.json"])
assert "register-file-onehot1" in log and "covers: 2 mapped and sized" in log, log[-1000:]
prove("lhd/lhd", root, lib, rtl, bank / "work")

# A larger bank with at most three ports is generated in the first cover already, without a mapped competitor. A fourth
# port leaves the first cover to the mapper.
for name, extra, first in (("large", False, True), ("ports", True, False)):
    big = root / name
    big.mkdir()
    rtl = big / "m.v"
    ports = ", input [4:0] e, output [7:0] x" if extra else ""
    rtl.write_text(f"""module m(input clk, we, input [4:0] a, b, c, input [7:0] d, output [7:0] y, z{ports});
  reg [7:0] data [0:31];
  always @(posedge clk) if (we) data[a] <= d;
  assign y = data[b]; assign z = data[c];{" assign x = data[e];" if extra else ""}
endmodule
""")
    log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", big / "work", "--set", f"synth.liberty={lib}",
               "--set", f"synth.sdc={sdc}", "--set", "synth.memory=flops", "--set", "synth.backsynth.calls=5",
               "--stats", "-d", "ware-direct"])
    before = log.split("backward cover ware")[0]
    assert ("register-file" in before) == first, log[-1500:]
    prove("lhd/lhd", root, lib, rtl, big / "work")

# One failing chain next to relaxed blocks. Each block gets its own recipe, the slow period is met with less area than
# the mapper alone, and what the search kept is the same design.
mix = root / "mix"
mix.mkdir()
rtl = mix / "m.v"
rtl.write_text("""module m(input clk, input we, input [1:0] wa, ra, input [3:0] a, b, c, d,
         output reg [8:0] crit, output reg [4:0] s0, output reg [3:0] q);
  reg [3:0] ar, br, cr, dr, rf [0:3]; reg wer; reg [1:0] war, rar;
  wire [7:0] product = ar * br;
  wire [4:0] sum = cr + dr;
  always @(posedge clk) begin
    ar <= a; br <= b; cr <= c; dr <= d; wer <= we; war <= wa; rar <= ra;
    if (wer) rf[war] <= dr;
    q <= rf[rar]; crit <= product + {cr, dr}; s0 <= sum;
  end
endmodule
""")


def search(direct, period):
    work = mix / f"{direct}_{period}"
    sdc = mix / f"{period}.sdc"
    sdc.write_text(f"create_clock -name clk -period {period} [get_ports clk]\n")
    report = mix / f"{direct}_{period}.json"
    log = run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--set", f"synth.liberty={lib}",
               "--set", f"synth.sdc={sdc}", "--set", "synth.mapper=bsyn", "--set", "synth.memory=flops",
               "--set", f"synth.ware.direct={direct}", "--stats", "-d", "ware-replay", "--result-json", report,
               "--emit", f"verilog:{mix}/{direct}_{period}.v"])
    design = json.loads(report.read_text())["qor"]["sta"]["designs"][0]
    return design, log, (mix / f"{direct}_{period}.v").read_text(), work


generic, *_ = search("false", 50)
small, log, net, work = search("auto", 50)
assert small["wns"] >= 0 and small["area"] < generic["area"], (small["area"], generic["area"], log[-800:])
covers = [line for line in log.splitlines() if "cover" in line]
assert any(re.search(r"covers: .* ware\d* kept", line) for line in covers), covers
assert "_g_csa_" in net and "_g_cpa_" in net
prove("lhd/lhd", root, lib, rtl, work)
tight, log, _, work = search("auto", 0.5)
assert "backward cover ware2 " in log, log[-800:]
prove("lhd/lhd", root, lib, rtl, work)


# Reuse the same workdir after a logic edit to force synthesis past the
# unchanged-invocation shortcut. The previous period and block IDs still fit.
plan = json.loads((mix / "auto_50/synth/ware_plan.json").read_text())
assert plan["target_ps"] > 0 and any(block["name"].startswith("_g_add_") for block in plan["blocks"]), plan
assert all("slack_ps" in b for b in plan["blocks"] if b["recipe"] != "logic")
rtl.write_text(rtl.read_text().replace("s0 <= sum;", "s0 <= sum ^ 5'h15;"))
_, log, _, work = search("auto", 50)
assert '"code":"ware-replay"' in log, log[-1000:]
prove("lhd/lhd", root, lib, rtl, work)

# A plan names blocks by module: one more operation in a module must not rename those of another.
blocks = []
for extra in ("", "^(b+{a[7:0], a[15:8]})"):
    rtl = mix / "named.v"
    rtl.write_text(f"""module a(input [15:0] a, b, output [15:0] y); assign y = (a+b){extra}; endmodule
    module z(input [15:0] a, b, output [15:0] y); assign y = (a+b)^(b+{{a[3:0], a[15:4]}}); endmodule
    module m(input clk, input [15:0] a, b, output reg [15:0] y, w);
      wire [15:0] p, q; a u1(a, b, p); z u2(b, a, q);
      always @(posedge clk) begin y <= p; w <= q; end
    endmodule
    """)
    work = mix / f"named{len(extra)}"
    run(["lhd/lhd", "synth", rtl, "--top", "m", "--workdir", work, "--set", f"synth.liberty={lib}", "--set", "synth.mapper=bsyn",
         "--set", f"synth.sdc={mix}/50.sdc", "--set", "synth.ware.direct=smallest", "--emit", f"verilog:{work}.v"])
    names = {}
    for module, number in re.findall(r"\b_g_add_([0-9a-f]{8})_(\d+)\b", work.with_suffix(".v").read_text()):
        names.setdefault(module, set()).add(number)
    blocks.append(names)
before, after = blocks
assert sum(map(len, after.values())) > sum(map(len, before.values())), blocks
same = [module for module in after if before.get(module) == after[module]]
assert len(same) == 1 and len(after[same[0]]) == 2, blocks
