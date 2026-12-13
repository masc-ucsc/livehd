#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Compare native cut budgets after fanout repair and sizing. See pass/tmap/README.md."""

import argparse
import json
import math
import subprocess
from pathlib import Path


def measure(work, budget):
    qor = json.loads((work / "result.json").read_text())["qor"]
    if "place" in qor:
        raise ValueError("use synthesis-only inputs for the mapped setup comparison")
    report = qor["abc"]
    if (report["mapper"], report["provider"]) != ("usyn", "native"):
        raise ValueError("cut trials require USYN with native mapping")
    if report["physical"]["cut_limit"] != budget:
        raise ValueError(f"requested cut budget {budget} did not reach the native mapper")
    audit = json.loads((work / "synth/fanout.json").read_text())
    sta = json.loads((work / "synth/timing.json").read_text())
    (timing,) = sta["designs"]
    ps = {"ps": 1, "ns": 1000, "us": 1000000}[sta["time_unit"]]
    slacks = {}
    for point in audit["setup_endpoints"]:
        pin = point["pin"]
        if pin in slacks:
            raise ValueError(f"ambiguous endpoint {pin} in {work}")
        slacks[pin] = point["slack_ps"]
    timed = {p: s for p, s in slacks.items() if s is not None}
    if (
        not timed
        or not all(math.isfinite(v) for v in timed.values())
        or not timing["constraints_complete"]
        or not timing["timing_cells_complete"]
    ):
        raise ValueError(f"incomplete setup timing in {work}")
    if not math.isclose(min(timed.values()), timing["wns"] * ps, rel_tol=1e-6, abs_tol=0.001):
        raise ValueError(f"setup audit differs from the final timing report in {work}")
    if any(audit[k] for k in ("unresolved", "undriven", "multiple_driver")) or audit["checked"]["over"]:
        raise ValueError(f"unresolved or over-limit fanout in {work}")
    return {
        "slacks": timed,
        "endpoints": sorted(slacks),
        "inv": audit["inverters"],
        "buf": audit["buffers"],
        "cells": timing["cells"],
        "area": timing["area"],
        "wns": timing["wns"] * ps,
        "tns": timing["tns"] * ps,
    }


def select(rows, percent):
    base = rows[0]
    ref = base["slacks"]
    ranked = sorted(ref.values())
    threshold = ranked[math.ceil(len(ref) * percent / 100) - 1]
    protected = [p for p, slack in ref.items() if slack <= threshold]
    best = base
    for row in rows[1:]:
        row.pop("reject", None)
        row.pop("min_gain_ps", None)
        slack = row["slacks"]
        if row["endpoints"] != base["endpoints"] or slack.keys() != ref.keys():
            row["reject"] = "endpoint coverage changed"
            continue
        row["min_gain_ps"] = min(slack[p] - ref[p] for p in protected)
        # A new critical path outside the original set can displace a protected one.
        ordered = sorted(slack.values())
        if row["min_gain_ps"] < 0:
            row["reject"] = "protected endpoint slowed"
        elif any(ordered[i] < ranked[i] for i in range(len(protected))):
            row["reject"] = "critical slack distribution worsened"
        elif any(row[k] < base[k] for k in ("wns", "tns")):
            row["reject"] = "setup timing worsened"
        elif row["area"] > base["area"]:
            row["reject"] = "area grew"
        elif row["inv"] + row["buf"] >= base["inv"] + base["buf"]:
            row["reject"] = "no reduction"
        elif row["inv"] + row["buf"] < best["inv"] + best["buf"]:
            best = row
    return best, len(protected)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lhd", default="bazel-bin/lhd/lhd")
    parser.add_argument("--workdir", required=True, type=Path)
    parser.add_argument("--protect", required=True, type=float, help="percent of worst setup endpoints, including ties")
    parser.add_argument("--cuts", type=int, nargs="+", required=True, help="baseline budget followed by trial budgets")
    parser.add_argument("args", nargs=argparse.REMAINDER, help="-- followed by lhd synth inputs and options")
    opt = parser.parse_args()
    if (
        not 0 < opt.protect <= 100
        or len(opt.cuts) < 2
        or any(not 1 <= k <= 64 for k in opt.cuts)
        or len(set(opt.cuts)) != len(opt.cuts)
    ):
        parser.error("use 0 < protect <= 100 and at least two distinct cut budgets in 1..64")
    synth = opt.args[1:]
    # lhd forwards everything after its own -- verbatim, including apparent flags.
    split = synth.index("--") if "--" in synth else len(synth)
    reserved = ("--workdir", "--emit", "--result-json", "pass.usyn.tmap_cut_limit=", "--set=pass.usyn.tmap_cut_limit=")
    if opt.args[:1] != ["--"] or any(a.startswith(reserved) for a in synth[:split]):
        parser.error("supply synth inputs after -- and let the trial runner manage outputs and cut budgets")
    opt.workdir.mkdir(parents=True)
    rows = []
    for budget in opt.cuts:
        work = opt.workdir / str(budget)
        work.mkdir()
        cmd = [
            opt.lhd,
            "synth",
            *synth[:split],
            "--workdir",
            str(work),
            "--result-json",
            str(work / "result.json"),
            "--emit",
            f"verilog:{work}/net.v",
            "--set",
            "synth.fanout.audit=true",
            "--set",
            "synth.place.virtual_buffers.realize=true",
            "--set",
            f"pass.usyn.tmap_cut_limit={budget}",
            *synth[split:],
        ]
        with (work / "run.log").open("w") as log:
            subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
        rows.append(dict(cuts=budget, **measure(work, budget)))
    winner, count = select(rows, opt.protect)
    result = {
        "selected": winner["cuts"],
        "protected": count,
        "timed": len(rows[0]["slacks"]),
        "protect_percent": opt.protect,
        "trials": [{k: v for k, v in r.items() if k not in ("slacks", "endpoints")} for r in rows],
    }
    text = json.dumps(result, indent=2, allow_nan=False)
    (opt.workdir / "selection.json").write_text(text + "\n")
    print(text)


if __name__ == "__main__":
    main()
