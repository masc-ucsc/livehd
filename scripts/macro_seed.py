#!/usr/bin/env python3
"""Measure macro arrangements through the project's placement and publish one replayable state in its workdir.

Candidates are the free control (the flow's own macro placement), the built-in generators and any supplied
placement states. Each runs the project's own recipe to the end of placement at every requested gp_seed, in a
fresh work directory, with the mid-flow resynthesis off. A fixed arrangement replaces free only when its mean
WNS and mean TNS over the seeds are both at least free's and one is better, and it never fails a route gate.
"""

import argparse
import concurrent.futures
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

GENERATORS = ("color-quadratic", "hierarchy-spread")
OWNED = {
    "synth.place",
    "synth.place.final",
    "synth.place.gp_seed",
    "synth.place.io_resynth",
    "synth.place.macro.measure",
    "synth.place.macro.arrangement_search",
    "synth.place.macro.seed_method",
    "synth.place.macro.seed_state",
}


def recipe(args):
    """Give each trial its own workdir and reports. Preserve the frontend arguments verbatim."""
    boundary = args.index("--") if "--" in args else len(args)
    inputs, tail = [], args[boundary:]
    skip = iter(args[:boundary])
    for arg in skip:
        if arg in ("--workdir", "--result-json", "--emit", "--emit-dir"):
            next(skip)
        elif arg == "--set":
            value = next(skip)
            if value.partition("=")[0] not in OWNED:
                inputs.extend([arg, value])
        else:
            inputs.append(arg)
    return inputs, tail


def finite(value):
    return type(value) in (float, int) and math.isfinite(value)


def project_resynth(args):
    for i, arg in enumerate(args[:-1]):
        if arg == "--set" and args[i + 1].startswith("synth.place.io_resynth="):
            return args[i + 1].partition("=")[2]
    return None


def trial(options, study, name, seed, state=None):
    directory = study / f"{name}-{seed}"
    directory.mkdir()
    work = directory / "work"
    result = directory / "result.json"
    # A trial is one arrangement through the whole flow: the macro plan must not explore on its own.
    settings = {"synth.place": "true", "synth.place.final": "true", "synth.place.gp_seed": str(seed), "synth.place.macro.arrangement_search": "false"}
    if not options.keep_resynth:
        settings["synth.place.io_resynth"] = "0"
    if state:
        settings["synth.place.macro.seed_state"] = str(state)
    else:
        settings["synth.place.macro.seed_method"] = name
    inputs, tail = recipe(options.recipe)
    cmd = [options.lhd, "synth", *inputs, "--workdir", str(work), "--result-json", str(result)]
    for k, v in settings.items():
        cmd.extend(["--set", f"{k}={v}"])
    start = time.monotonic()
    with (directory / "run.log").open("w") as log:
        rc = subprocess.run(cmd + tail, stdout=log, stderr=subprocess.STDOUT, check=False).returncode
    row = {"candidate": name, "gp_seed": seed, "directory": str(directory), "exit_code": rc, "seconds": time.monotonic() - start}
    if state is not None:
        row["input_state"] = str(state)
    try:
        data = json.loads(result.read_text())
        qor = data.get("qor", {}).get("place", {})
        gate = qor.get("legroute", {}).get("failure", {}).get("failed")
        route = qor.get("global_route", {})
        row["route_gate"] = route.get("verdict", {True: "failed", False: "passed", None: "unmeasured"}[gate])
        if route:
            row["global_route"] = route
        if rc or data["status"] != "pass":
            raise ValueError(data.get("error", {}).get("message", "incomplete synth"))
        row["design"] = data["qor"]["top"]
        if data.get("steps", {}).get("stopped_after") == "global_router":
            row.update(wns_ps=route.get("wns_ps"), tns_ps=route.get("tns_ps"), hpwl_um=qor.get("hpwl_um"))
        else:
            unit = {"s": 1e12, "ms": 1e9, "us": 1e6, "ns": 1e3, "ps": 1, "fs": 1e-3}[qor["time_unit"]]
            row.update(wns_ps=qor["wns"] * unit, tns_ps=qor["tns"] * unit, hpwl_um=qor.get("hpwl_um"))
        if not all(finite(row[k]) for k in ("wns_ps", "tns_ps")):
            raise ValueError("unconstrained or nonfinite slack")
        if name != "free":
            place = work / "synth/place"
            picked = next((p for p in (place / "macro/macro_seed.json", place / "macro_seed.json") if p.is_file()), None)
            if picked is None:
                # The generator found no movable hard macro and the macros (if any) placed freely.
                row["no_macros"] = True
            else:
                kept = study / f"state-{name}-{seed}.json"
                shutil.copyfile(picked, kept)
                row["state"] = str(kept)
        row["valid"] = row["route_gate"] != "failed"
    except (KeyError, IndexError, TypeError, ValueError, OSError, StopIteration) as error:
        row["error"] = str(error)
        row["valid"] = False
    if not options.keep_trials:
        # A large design's work directory holds gigabytes. The report and the log are the evidence.
        shutil.rmtree(work, ignore_errors=True)
        result.unlink(missing_ok=True)
    return row


def summarize(rows, seeds):
    """Per candidate: every seed must be valid; means and worst case of the slack."""
    summary = {}
    for name in dict.fromkeys(r["candidate"] for r in rows):
        mine = [r for r in rows if r["candidate"] == name]
        entry = {"seeds": sorted(r["gp_seed"] for r in mine)}
        entry["valid"] = len(mine) == len(seeds) and all(r.get("valid") for r in mine)
        if entry["valid"]:
            entry["mean_wns_ps"] = sum(r["wns_ps"] for r in mine) / len(mine)
            entry["mean_tns_ps"] = sum(r["tns_ps"] for r in mine) / len(mine)
            entry["worst_wns_ps"] = min(r["wns_ps"] for r in mine)
            states = {Path(r["state"]).read_bytes() for r in mine if "state" in r}
            entry["state_stable"] = len(states) <= 1
        summary[name] = entry
    return summary


def pick(summary):
    control = summary["free"]
    best, best_key = "free", None
    if control["valid"]:
        best_key = (control["mean_wns_ps"], control["mean_tns_ps"])
    for name, entry in summary.items():
        if name == "free" or not entry["valid"]:
            continue
        key = (entry["mean_wns_ps"], entry["mean_tns_ps"])
        if control["valid"] and (key[0] < control["mean_wns_ps"] or key[1] < control["mean_tns_ps"]):
            continue
        if best_key is None or key > best_key:
            best, best_key = name, key
    return best


def select(options):
    root = options.workdir.resolve() / "macro_seed"
    root.mkdir(parents=True, exist_ok=True)
    study = Path(tempfile.mkdtemp(prefix="study-", dir=root))
    seeds = options.seeds
    report = {
        "schema_version": 2,
        "lhd": str(options.lhd),
        "synth_args": options.recipe,
        "gp_seeds": seeds,
        "io_resynth": project_resynth(options.recipe) if options.keep_resynth else "0",
        "trials": [],
    }
    candidates = [("free", None), *[(g, None) for g in GENERATORS], *[(f"input-{i}", p.resolve()) for i, p in enumerate(options.candidate)]]

    def run(batch):
        with concurrent.futures.ThreadPoolExecutor(max_workers=options.parallel) as pool:
            futures = [pool.submit(trial, options, study, name, seed, state) for name, seed, state in batch]
            for future in concurrent.futures.as_completed(futures):
                row = future.result()
                report["trials"].append(row)
                (study / "scores.json").write_text(json.dumps(report, indent=2) + "\n")
                print("trial", row["candidate"], row["gp_seed"], row.get("wns_ps"), row.get("tns_ps"), row.get("route_gate"),
                      row.get("error", ""), round(row["seconds"], 1), flush=True)

    # The first seed finds out which candidates exist for this design (a design without movable hard macros has none).
    run([(name, seeds[0], state) for name, state in candidates])
    first = {r["candidate"]: r for r in report["trials"]}
    if not first["free"].get("valid"):
        raise ValueError(f"the free control has no comparable timing or failed its route gate: {study}")
    alive = [(name, state) for name, state in candidates if name == "free" or (first[name].get("valid") and "state" in first[name])]
    if len(alive) > 1:
        run([(name, seed, state) for seed in seeds[1:] for name, state in alive])
    rows = [r for r in report["trials"] if r["candidate"] in dict(alive)]
    report["summary"] = summarize(rows, seeds)
    winner = pick(report["summary"])
    report["selected"] = winner
    (study / "scores.json").write_text(json.dumps(report, indent=2) + "\n")
    design = first["free"]["design"]
    if winner == "free":
        state = [{
            "class": "livehd.placement.state",
            "schema_version": 1,
            "id": "macro-positions",
            "design": design,
            "automatic_reuse": False,
            "templates": [{"module": design, "hints": []}],
        }]
    else:
        state = json.loads(Path(first[winner]["state"]).read_text())
    # The state and its evidence are published together. Separate studies never share a scratch file.
    state[0]["selection"] = {"candidate": winner, "scores": str(study / "scores.json"), "gp_seeds": seeds,
                             **{k: v for k, v in report["summary"][winner].items() if k.endswith("_ps")}}
    pending = study / "selected.tmp"
    pending.write_text(json.dumps(state, indent=2) + "\n")
    selected = study.parent / "selected.json"
    os.replace(pending, selected)
    print(f"selected {winner} for {study.parent.parent}. Explicit replay: --set synth.place.macro.seed_state={selected}", flush=True)
    return selected


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--lhd", default="bazel-bin/lhd/lhd")
    p.add_argument("--workdir", type=Path, required=True, help="the project workdir that later lhd synth runs use")
    p.add_argument("--candidate", type=Path, action="append", default=[], help="additional macro placement state (repeatable)")
    p.add_argument("--seeds", default="1000,1001,1002", help="comma-separated synth.place.gp_seed values each candidate runs at")
    p.add_argument("--parallel", type=int, default=1, help="trials run at once (each takes the recipe's lhd.jobs and memory)")
    p.add_argument("--keep-trials", action="store_true", help="keep every trial's work directory (large)")
    p.add_argument("--keep-resynth", action="store_true", help="keep the recipe's synth.place.io_resynth instead of 0")
    p.add_argument("recipe", nargs=argparse.REMAINDER, help="-- followed by the project's lhd synth arguments")
    options = p.parse_args()
    if not options.recipe or options.recipe[0] != "--":
        p.error("supply the synthesis recipe after --")
    options.recipe = options.recipe[1:]
    try:
        options.seeds = [int(s) for s in options.seeds.split(",") if s]
    except ValueError:
        p.error("--seeds takes comma-separated integers")
    if not options.seeds or options.parallel < 1:
        p.error("need at least one seed and one parallel trial")
    try:
        select(options)
    except (OSError, ValueError) as error:
        sys.exit(str(error))


if __name__ == "__main__":
    main()
