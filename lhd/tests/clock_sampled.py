#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A falling-edge gate enable maps to a rising-edge flop behind a clock inverter."""

import json
import math
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, "lhd/tests")
from sky130_fixture import DATA, lib_cell

root = Path(os.environ["TEST_TMPDIR"])
source = root / "bank.v"
source.write_text("""module bank(input clk, run, ready, input [15:0] traffic, input [7:0] d,
            output reg [7:0] q, output reg [15:0] observed);
  reg sample;
  always @(negedge clk) sample <= run & ready;
  wire gclk = clk & sample;
  always @(posedge gclk) q <= d;
  always @(posedge clk) observed <= traffic;
endmodule
""")
lib = DATA / "sky130hd.lib"


def run(tag, *args):
    result = root / f"{tag}.json"
    cmd = ["lhd/lhd", *args, "--workdir", root / tag, "--result-json", result]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert not proc.returncode, (cmd, proc.stderr[-1200:])
    return json.loads(result.read_text())


def lg(tag):
    return "lg:" + str(root / (tag + "_lg"))


run("models", "pass", "liberty", "gensim", lib, "--emit-dir", lg("models"))
run(
    "ref",
    "compile",
    source,
    "--reader",
    "slang",
    "--top",
    "bank",
    "--emit-dir",
    lg("ref"),
)


def synth(tag, high=1, library=lib):
    sdc = root / (tag + ".sdc")
    sdc.write_text(
        f"create_clock -name clk -period 2 -waveform {{0 {high}}} [get_ports clk]\n"
        "set_input_delay -clock clk 0.97 [get_ports run]\n"
        "set_input_delay -clock clk 0.3 [get_ports {d ready}]\n"
        "set_input_delay -clock clk 3.95 [get_ports traffic]\n"
        "set_output_delay -clock clk 0.1 [all_outputs]\n"
    )
    settings = [
        f"synth.liberty={library}",
        f"synth.sdc={sdc}",
        "synth.mapper=bsyn",
        "synth.covers=false",
        # The promoted search must find the faster cell itself: design sizing leaves every cell as mapped.
        "synth.timing.max_cell_percent=0",
        "synth.clock.gate=false",
        "synth.clock.report=true",
        "lhd.incremental=false",
        "synth.backsynth.clock_priority=" + str(tag != "base").lower(),
        "synth.backsynth.predict_clock=" + str(tag == "predict").lower(),
    ]
    result = run(
        tag,
        "synth",
        source,
        "--reader",
        "slang",
        "--top",
        "bank",
        *[arg for option in settings for arg in ("--set", option)],
        "--stats",
        "--emit-dir",
        lg(tag),
    )
    reports = root / tag / "synth"
    (gate,) = json.loads((reports / "pcrs_clock_structure.json").read_text())[
        "gating_functions"
    ]
    assert gate["style"] == "discrete_and_edge_enable" and gate["flop_clock_pins"] == 8
    stats = result["qor"]["bsyn"]
    (row,) = stats["clock_controls"]
    assert row["pin"].endswith("sample:D"), row
    check = row["seed"]
    assert check["kind"] == "sampled"
    if library == lib:
        (timing,) = json.loads((reports / "timing.json").read_text())["designs"]
        assert timing["constraints_complete"] and timing["timing_cells_complete"]
        assert not timing["unsupported"], timing["unsupported"]
        assert stats["selected"]["timed_endpoints"] == stats["selected"]["endpoints"]
        for snapshot in (check, row["selected"]):
            assert snapshot["checks_complete"] and snapshot["clock"] == "clk/fall"
            assert snapshot["setup_edge"] == snapshot["minimum"]["edge"] == "rise"
            assert snapshot["setup"] == snapshot["hold"] == "timed"
            assert snapshot["path"]["depth"] >= 1
    else:
        assert (
            not check["checks_complete"]
            and stats["budget_reason"] == "incomplete_clock_checks"
        )
        assert not stats["trials"] and not stats["commits"]
    proof = run(
        tag + "_proof",
        "lec",
        "--ref",
        lg("ref"),
        "--impl",
        lg(tag),
        "--lib",
        lg("models"),
        "--top",
        "bank",
        "--set",
        "formal.effort=proof",
    )
    assert proof["lec"]["verdict"] == "proven-full" and not proof["lec"]["bounded"]
    assert "trusted:0" in proof["recipe"][-1]
    return row


base = synth("base")
priority = synth("priority")
assert priority["seed"] == base["seed"]
assert base["seed"]["rank"] == 17 and not base["visits"]
assert priority["promoted"] and priority["eligible_visits"]
normal = priority["seed"]
assert normal["setup_ps"] < 0 and normal["hold_ps"] > 0
assert priority["accepted"] and priority["rejected"]
assert priority["selected"]["setup_ps"] > normal["setup_ps"]
assert priority["selected"]["hold_ps"] > 0
for high in (0.8, 1.2):
    shifted = synth(str(high), high)["seed"]
    delta = (high - 1) * 1000
    assert math.isclose(shifted["setup_ps"], normal["setup_ps"] + delta, abs_tol=0.01)
    assert math.isclose(shifted["hold_ps"], normal["hold_ps"] - delta, abs_tol=0.01)
predicted = synth("predict")["seed"]
reserve = predicted["insertion_reserve_ps"]
assert reserve > 0 and predicted["hold_ps"] == normal["hold_ps"]
assert math.isclose(predicted["setup_ps"] + reserve, normal["setup_ps"], abs_tol=0.01)

# Matching edges still need to agree with the flop's clocked_on function.
text = lib.read_text()
wrong = root / "wrong.lib"
wrong.write_text(
    text.replace("setup_rising", "setup_falling").replace("hold_rising", "hold_falling")
)
mismatch = synth("mismatch", library=wrong)["seed"]
assert mismatch["setup_edge"] == mismatch["minimum"]["edge"] == "fall"
assert mismatch["setup"] == mismatch["hold"] == "timed"
missing = root / "missing.lib"
cell = lib_cell(text, "sky130_fd_sc_hd__dfxtp_1")
pos = cell.index('timing_type : "hold_rising"')
missing.write_text(
    text.replace(
        cell,
        cell[: cell.rindex("timing ()", 0, pos)] + cell[cell.index("}", pos) + 1 :],
    )
)
assert synth("missing", library=missing)["seed"]["hold"] == "missing_arc"
