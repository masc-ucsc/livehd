#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A placement leaves what it struggled with in its workdir. The next run follows it and does not repeat a failure."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

root = Path(os.environ["TEST_TMPDIR"])
tech = Path("tech/lhdfake2n/base")
clock = root / "top.sdc"
clock.write_text("create_clock -name clk -period 1 [get_ports clk]\n")
core = root / "core.v"
core.write_text("""module core(input clk, input [7:0] a, b, output reg [8:0] y);
  reg [7:0] ra, rb;
  always @(posedge clk) begin
    ra <= a;
    rb <= b;
    y <= ra + rb;
  end
endmodule
""")
single = root / "single.v"
single.write_text("""module single(input clk, input we, input [5:0] wa, ra, input [15:0] d, a, b, output reg [15:0] y);
  reg [15:0] mem [0:63];
  reg [15:0] q;
  always @(posedge clk) begin
    if (we) mem[wa] <= d;
    q <= mem[ra];
    y <= (a ^ q) + b;
  end
endmodule
""")
bank = root / "bank.v"
bank.write_text("""module bank(input clk, input [5:0] addr, input [7:0] we, input [7:0] d, output reg [7:0] q);
  wire [7:0] out [0:7];
  generate for (genvar b = 0; b < 8; b = b + 1) begin : chunk
    reg [7:0] mem [0:63];
    reg [7:0] rd;
    always @(posedge clk) begin
      if (we[b]) mem[addr] <= d;
      rd <= mem[addr];
    end
    assign out[b] = rd;
  end endgenerate
  always @(posedge clk) q <= out[addr[2:0]];
endmodule
""")
# A twentieth of the tracks: no placement of the first design has a global route.
SHORT = "synth.place.legroute.real_share=0.05"
FIXED = ("synth.place.utilization=0.25", "synth.place.allow_increase_area=false")
MEMORIES = ("synth.memory=sram", "synth.memory.max_bits=257", "synth.place.halo_tracks=0.5", "synth.place.io_resynth=0")
GATE = ("--until", "global_router")
SPREAD, CHANNEL = "synth.place.spread", "synth.place.macro.channel_tracks"
# What a failed run says at its end, instead of sending everybody to a learning run.
NEXT = "The next full run of this command tries "


class Run:
    """One command: its exit code, its log, the codes of its diagnostics, its result and the record that it leaves."""

    def __init__(self, work, *settings, source=core, until=GATE):
        result, diagnostics = root / "result.json", root / "diagnostics.jsonl"
        top = re.search(r"module (\w+)", source.read_text())[1]
        args = ["lhd/lhd", "synth", source, "--top", top, "--workdir", work, *until, "--result-json", result,
                "--emit", f"diagnostics:{diagnostics}", "-q"]
        for option in (f"synth.liberty={tech}/cells.lib", f"synth.lef={tech}/wireframe.tech.lef,{tech}/wireframe.lef", "synth.rcx_rules=",
                       f"synth.sdc={clock}", "synth.place=true", "synth.route=true", "synth.place.legalize=true", "synth.place.fp=false",
                       "synth.place.grid.density=8", "synth.place.iterations=80", "synth.place.io_iterations=20",
                       "synth.place.legroute.plan.tile_rounds=1", "synth.place.learn.trials=0", *settings):
            args += ["--set", option]
        p = subprocess.run(args, text=True, capture_output=True)
        self.code, self.log = p.returncode, p.stderr
        self.result = json.loads(result.read_text())
        self.diagnostics = [json.loads(line) for line in diagnostics.read_text().splitlines()]
        self.file = work / "place_difficulties.json"
        self.record = json.loads(self.file.read_text())
        self.last = self.record["runs"][-1]

    def expect(self, code, stage, verdict, runs=None):
        assert (self.code, self.last["stage"], self.last["verdict"]) == (code, stage, verdict), (self.code, self.last, self.log[-2000:])
        assert runs is None or len(self.record["runs"]) == runs, self.record["runs"]
        # A failed run says that the record exists, a clean one has nothing to say.
        told = f"see {self.file}" in self.log or f"recorded in {self.file}" in self.log
        assert told == (str(self.file) in self.result["outputs"]) == (verdict == "failed"), (self.log[-2000:], self.result["outputs"])
        return self

    def places(self, kind):
        return sum(d["places"] for d in self.record["difficulties"] if d["kind"] == kind)

    def codes(self):
        return [d["code"] for d in self.diagnostics]

    def proposals(self, status="proposed"):
        return [list(a["options"]) for a in self.record["adjustments"] if a["source"] == "flow" and a["status"] == status]


def after(name, record):
    """A new workdir with the record of an earlier run."""
    work = root / name
    work.mkdir()
    (work / "place_difficulties.json").write_text(json.dumps(record))
    return work


def check_fixed_core():
    # A clean run leaves its own line and no advice.
    clean = Run(root / "clean", *FIXED).expect(0, "global_route", "passed", 1)
    assert not clean.record["difficulties"] and not clean.record["adjustments"], clean.record
    assert clean.last["result"]["wire_length_um"] > 0, clean.last
    routed = Run(root / "clean", *FIXED, until=()).expect(0, "detailed_route", "passed", 2)
    assert routed.last["result"]["open_nets"] == 0, routed.last

    # A failure names its places and proposes what to change.
    work = root / "short"
    first = Run(work, *FIXED, SHORT).expect(0, "global_route", "failed", 1)
    assert first.last["result"]["overflow_tracks"] > 0, first.last
    crowded = [d for d in first.record["difficulties"] if d["unit"] == "tracks"]
    assert crowded and all(d["status"] == "open" and d["need"] > d["have"] and d["nets"] for d in crowded), first.record["difficulties"]
    assert first.proposals() == [[SPREAD]], first.record["adjustments"]
    assert NEXT + SPREAD in first.log and "placement-calibration" not in first.codes(), first.log[-2000:]

    # The same command does not repeat it.
    second = Run(work, *FIXED, SHORT).expect(0, "global_route", "failed", 2)
    assert "run 1 failed with these settings, trying " + SPREAD in second.log, second.log[-2000:]
    assert second.last["applied"] == [first.record["adjustments"][0]["id"]], second.last
    assert first.record["adjustments"][0]["options"].items() <= second.last["options"].items(), second.last
    assert second.record["adjustments"][0]["result"]["run"] == 2, second.record["adjustments"]

    # What an agent writes is followed and kept. An entry with a value that no run can take is skipped as a whole.
    mine = {"status": "active", "source": "agent", "options": {"synth.place.gp_seed": "7"}, "note": "another start"}
    wrong = {"status": "active", "source": "agent", "options": {"synth.place.halo_tracks": "abc", "synth.place.stop_overflow": "0.2"}}
    second.file.write_text(json.dumps(second.record | {"adjustments": [a | {"status": "off"} for a in second.record["adjustments"]] + [mine, wrong]}))
    third = Run(work, *FIXED, SHORT).expect(0, "global_route", "failed", 3)
    assert "options from earlier runs: synth.place.gp_seed=7 (" in third.log, third.log[-2000:]
    assert third.last["options"]["synth.place.gp_seed"] == "7", third.last
    kept, skipped = [a for a in third.record["adjustments"] if a["source"] == "agent"]
    assert mine.items() <= kept.items() and kept["result"]["verdict"] == "failed", kept
    assert wrong.items() <= skipped.items() and "result" not in skipped, skipped
    assert any(d["code"] == "place-difficulties" and str(third.file) in d["message"] for d in third.diagnostics), third.diagnostics
    assert third.proposals("off") == [[SPREAD]] and not third.proposals(), third.record["adjustments"]

    # Learning off and a replayed session write the record and follow nothing.
    trace = root / "trace.jsonl"
    trace.write_text('{"seq": 1, "cmd": "note", "text": "nothing"}\n')
    for name, setting in (("off", "synth.place.learn=off"), ("replay", f"synth.place.gui.replay={trace}")):
        alone = Run(after(name, first.record), *FIXED, SHORT, setting)
        assert len(alone.record["runs"]) == 2 and not alone.last["applied"] and NEXT not in alone.log, (alone.last, alone.log[-2000:])

    # Another source with the same top, and other constraints under the same name, are other commands.
    twin = root / "twin.v"
    twin.write_text(core.read_text())
    others = {"source": Run(after("source", first.record), *FIXED, SHORT, source=twin)}
    clock.write_text("create_clock -name clk -period 2 [get_ports clk]\n")
    others["clock"] = Run(after("clock", first.record), *FIXED, SHORT)
    clock.write_text("create_clock -name clk -period 1 [get_ports clk]\n")
    for name, other in others.items():
        assert len(other.record["runs"]) == 2 and not other.last["applied"], (name, other.last)

    # A color that no cell has does nothing, and the run says so.
    assert "place-spread" in Run(root / "color", *FIXED, f"{SPREAD}=no_such_color").codes()


def check_route():
    # The restart that the error suggests is another command. It leaves the failure and its proposals as they are.
    work = root / "restart"
    stopped = Run(work, *FIXED, SHORT, "lhd.steps=light", until=()).expect(13, "global_route", "failed", 1)
    waved = Run(work, *FIXED, SHORT, "lhd.steps=light", "synth.place.legroute.continue_on_failure=true", until=("--from", "global_router"))
    assert waved.code == 0 and waved.record["runs"][0] == stopped.last and len(waved.record["runs"]) == 2, waved.record["runs"]
    assert waved.proposals() == stopped.proposals(), waved.record["adjustments"]

    # Nets without wires are listed once, although the check of the wires finds them again.
    lost = Run(root / "lost", *FIXED, "synth.dr.work_limit=40", until=()).expect(0, "detailed_route", "failed", 1)
    assert lost.places("open") == lost.last["result"]["open_nets"] > 0, lost.record["difficulties"]
    assert lost.places("rule") == lost.last["result"]["rule_findings"] == 0, lost.record["difficulties"]

    # A run that gets past its rip-ups names the gcell where most searches gave up, with its nets and colors.
    ripped = Run(root / "ripped", "synth.place.utilization=0.6", "synth.place.allow_increase_area=false",
                 "synth.place.legroute.continue_on_failure=true", *(f"synth.dr.{o}=0" for o in ("gcell_margin", "retry_frac", "sat_repair", "atomic")),
                 until=()).expect(0, "detailed_route", "passed", 1)
    hard = next(d for d in ripped.record["difficulties"] if d["kind"] == "rip_up")
    assert hard["got_past"] and hard["need"] > hard["have"] and hard["nets"] and hard["colors"] and "box_um" in hard, hard

    # A detailed router that hangs is a failure too.
    hung = Run(root / "hung", *FIXED, "synth.dr.watchdog_s=0.000001", until=())
    assert hung.code and hung.last["verdict"] == "failed" and "watchdog" in hung.last["stopped"], (hung.code, hung.last)


def check_search():
    # No core size works: the last one leaves its places.
    search = ("synth.place.area_search.start=0.3875", "synth.place.area_restarts=2")
    small = Run(root / "small", *search, SHORT).expect(7, "global_route", "failed", 1)
    crowded = [d for d in small.record["difficulties"] if d["unit"] == "tracks"]
    assert crowded and all(d["nets"] for d in crowded), small.record["difficulties"]
    assert small.proposals() == [[SPREAD]] and NEXT + SPREAD in small.log, small.record["adjustments"]
    # The first one works and a denser one does not: this is no failure.
    dense = Run(root / "dense", *search, "synth.place.legroute.real_share=0.1", until=()).expect(0, "detailed_route", "passed", 1)
    assert "0.5938 not routable" in dense.log and not dense.record["adjustments"], (dense.log[-2000:], dense.record)


def check_memories():
    # A trial whose memory does not fit is over, although it stops before the placement starts. The next run goes on.
    work, tight = root / "tight", ("synth.place.die=0,0,30,30", "synth.place.legroute.real_share=0.08")
    first = Run(work, *MEMORIES, *tight, source=single).expect(0, "global_route", "failed", 1)
    wide = first.record["adjustments"][0] | {"options": {CHANNEL: "1300"}}
    first.file.write_text(json.dumps(first.record | {"adjustments": [wide, *first.record["adjustments"][1:]]}))
    second = Run(work, *MEMORIES, *tight, source=single)
    assert second.code == 7 and second.last["run"] == 2 and "does not fit" in second.last["stopped"], (second.code, second.last)
    assert second.record["adjustments"][0]["status"] == "off", second.record["adjustments"]
    assert NEXT + SPREAD in second.log and "placement-calibration" not in second.codes(), second.log[-2000:]
    third = Run(work, *MEMORIES, *tight, source=single).expect(0, "global_route", "failed", 3)
    assert f"run 1 failed with these settings, trying {SPREAD}" in third.log, third.log[-2000:]

    # Only the gate searches longer for the nets that a small budget leaves open. So the check behind the buffers fails,
    # and the record takes it instead of the gate that passed.
    late = Run(root / "late", *MEMORIES, *FIXED, "synth.place.legroute.plan.net_pops=1", "synth.place.channel_refine=false", source=bank)
    late.expect(0, "global_route", "failed", 1)
    checks = late.result["qor"]["place"]["global_route"]
    assert not checks["before_edits"]["failed"] and checks["capacity"]["failed"], checks
    assert late.last["result"]["unconnected_nets"] == checks["capacity"]["unrouted"] == late.places("unconnected") > 0, late.last
    assert late.last["effort"]["placements"] == 1 and late.proposals(), (late.last, late.record["adjustments"])

    # A core search gives the named colors room in its first attempt, and where it places the memories again.
    # Flattening can qualify the names. Use a color that the preceding placement actually reported.
    color = next(d["colors"][0] for d in late.record["difficulties"] if d["kind"] == "unconnected" and d["colors"])
    named = ("synth.place.legroute.real_share=0.1", "synth.place.area_search.start=0.525", f"{SPREAD}={color}")
    once = Run(root / "once", *MEMORIES, *named, "synth.place.area_restarts=1", source=bank).expect(7, "global_route", "failed", 1)
    assert once.last["effort"]["spread_cells"] >= once.last["effort"]["padded_cells"] > 0, once.last
    again = Run(root / "again", *MEMORIES, *named, "synth.place.area_restarts=2", source=bank).expect(7, "global_route", "failed", 1)
    assert re.search(r"with 0 measured colors\n(.*\n)*macro replan: .* in 1 colors, [1-9]\d* temporarily padded cells", again.log), again.log[-3000:]

    # Memories without a gap: the wires between them break rules, and nets stay open at their pins.
    dense = Run(root / "dense", *MEMORIES[:2], "synth.place.gp_seed=6", "synth.place.halo_tracks=0", "synth.place.io_resynth=0", "synth.place.utilization=0.65",
                "synth.place.allow_increase_area=false", source=bank, until=()).expect(0, "detailed_route", "failed", 1)
    for kind, result in (("open", "open_nets"), ("rule", "rule_findings")):
        listed = [d for d in dense.record["difficulties"] if d["kind"] == kind]
        assert dense.places(kind) + dense.last.get("not_listed", {}).get(kind, 0) == dense.last["result"][result] > 0, dense.last
        assert any("mem" in d["where"] for d in listed) and all(d["nets"] and "box_um" in d for d in listed), listed


group = sys.argv[1] if len(sys.argv) > 1 else "all"
for name, checks in {"core": [check_fixed_core], "route": [check_route, check_search], "memories": [check_memories]}.items():
    if group in (name, "all"):
        for check in checks:
            check()
