#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Shared definitions, occurrence specialization, and incremental source edits.

The report under qor.abc has one row per mapped region with its cache state. The
mapping cache lives in <workdir>/bsyn_cache.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(tempfile.mkdtemp(prefix="synth-instances-", dir=os.environ.get("TEST_TMPDIR")))
lhd = str(Path("lhd/lhd").resolve())
source = root / "instances.v"
reference = root / "reference.v"
library = "inou/prp/tests/abc/test.lib"
mode = sys.argv[1] if len(sys.argv) > 1 else "default"
if mode not in ("default", "occurrences") or len(sys.argv) > 2:
    raise SystemExit("usage: lhd_synth_instances_smoke.py [default|occurrences]")
per_occurrence = mode == "occurrences"


def write_design(edited=False):
    source.write_text('''module lane #(parameter FLIP=0)(input a,b,c, output p,n,y);
wire t = a & b;
assign p = FLIP ? (a | b) : t;
assign n = ~p;
assign y = p & c;
endmodule
module top(input a,b,c,d, output lp,ln,ly,rp,rn,ry,sp,sn,sy);
lane #(.FLIP(EDIT)) left(a,b,c,lp,ln,ly);
lane #(.FLIP(0)) right(b,c,d,rp,rn,ry);
lane #(.FLIP(0)) spare(c,d,a,sp,sn,sy);
endmodule
'''.replace("EDIT", "1" if edited else "0"))
    # Flat hand-written oracle does not reuse parameter elaboration or hierarchy.
    reference.write_text('''module top(input a,b,c,d, output lp,ln,ly,rp,rn,ry,sp,sn,sy);
assign lp = a OP b;
assign ln = ~lp;
assign ly = lp & c;
assign rp = b & c;
assign rn = ~rp;
assign ry = rp & d;
assign sp = c & d;
assign sn = ~sp;
assign sy = sp & a;
endmodule
'''.replace("OP", "|" if edited else "&"))


def run(label, args):
    envelope = root / (label + ".result.json")
    result = subprocess.run([lhd, *args, "--result-json", str(envelope), "-q"], capture_output=True, text=True, timeout=25)
    assert result.returncode == 0, (label, result.stdout, result.stderr, envelope.read_text() if envelope.exists() else "no result")
    value = json.loads(envelope.read_text())
    assert value["status"] == "pass", (label, value)
    return value


run("models", ["pass", "liberty", "gensim", library, "--emit-dir", "lg:" + str(root / "models")])
# Shared definitions and occurrence colors must survive into the mapper cache.
base = ["synth", str(source), "--top", "top", "--set", "compile.upass.inline=false",
        "--set", "synth.flat_sweep=false", "--set", "synth.mapper=bsyn", "--set", "synth.liberty=" + library, "--set", "synth.timing=false",
        # The fixture is smaller than the reuse threshold (pass.color.reuse_min_ge, default 64 GE): pin reuse on.
        "--set", "pass.color.reuse_min_ge=0"]


def mapped(report):
    return sorted((row["gates"], round(row["area"], 6)) for row in report["regions"])


def synth(label, directory):
    value = run(label, base + ["--workdir", str(directory), "--emit", "verilog:" + str(root / (label + ".v"))])
    report = value["qor"]["abc"]
    assert report["kind"] == "technology-map" and report["mapper"] == "bsyn" and report["regions"], (label, report)
    cache, rows = report["incremental"], report["regions"]
    assert cache["enabled"] and (cache["invalid"], cache["store_failed"]) == (0, 0), (label, cache)
    hits = sum(row["cache"] == "hit" for row in rows)
    assert (cache["regions"], cache["hits"], cache["misses"]) == (len(rows), hits, len(rows) - hits), (label, cache)
    return report


def cold_run(label, directory):
    report = synth(label, directory)
    # A fresh workdir replays nothing from an earlier run. The one hit allowed is WITHIN the run: `right` and `spare` are the
    # same function and the e-graph engine canonicalizes them to the same region body, so the second maps from the first.
    assert report["incremental"]["hits"] <= 1, (label, report["incremental"])
    return report


def prove(label, directory):
    value = run(label, ["lec", "--set", "formal.effort=proof", "--impl", "lg:" + str(directory / "synth/net"),
                        "--ref", "verilog:" + str(reference),
                        "--lib", "lg:" + str(root / "models"), "--top", "top", "--workdir", str(root / label)])
    assert value["lec"]["verdict"] == "proven-full" and value["lec"]["solver"] == "cvc5", (label, value)


work = root / "incremental"
write_design()
cold = cold_run("cold", work)
assert len(cold["regions"]) > 1, cold["regions"]
prove("cold-oracle", work)
for label in ("warm1", "warm2", "comment"):
    if label == "comment":
        source.write_text(source.read_text() + "// comment without semantic change\n")
    report = synth(label, work)
    assert report["incremental"]["misses"] == 0 and mapped(report) == mapped(cold), (label, report)
    assert (root / (label + ".v")).read_bytes() == (root / "cold.v").read_bytes(), label
write_design(edited=True)
edited = synth("edited", work)
# Only `left` changes: its definition is mapped again and the unchanged shared implementation is reused.
assert edited["incremental"]["misses"] and edited["incremental"]["hits"], edited
prove("edited-oracle", work)
fresh_dir = root / "fresh"
fresh = cold_run("fresh", fresh_dir)
prove("fresh-oracle", fresh_dir)
# Reusing unchanged regions must yield the same design as a fresh run.
assert mapped(edited) == mapped(fresh), (edited, fresh)
assert (root / "edited.v").read_bytes() == (root / "fresh.v").read_bytes()
print("shared-instance synthesis and independent flat-oracle LEC passed:", root)
