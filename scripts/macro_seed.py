#!/usr/bin/env python3
"""Measure macro-stage candidates and publish one replayable placement state in a project workdir."""

import argparse
import json
import math
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

GENERATORS = ("color-quadratic", "hierarchy-spread")


def recipe(args, overrides):
    """Give each trial its own workdir, reports and stage controls. Preserve frontend arguments verbatim."""
    boundary = args.index("--") if "--" in args else len(args)
    inputs, tail = [], args[boundary:]
    skip = iter(args[:boundary])
    for arg in skip:
        if arg in ("--workdir", "--result-json", "--emit", "--emit-dir"):
            next(skip)
        elif arg == "--set":
            value = next(skip)
            if value.partition("=")[0] not in overrides:
                inputs.extend([arg, value])
        else:
            inputs.append(arg)
    return inputs, tail


def finite(value):
    return type(value) in (float, int) and math.isfinite(value)


def trial(exe, args, directory, name, *, macro_only, state=None):
    directory.mkdir()
    work = directory / "work"
    result = directory / "result.json"
    settings = {
        "synth.place": "true",
        "synth.place.final": str(not macro_only).lower(),
        "synth.place.macro.measure": str(macro_only).lower(),
    }
    if macro_only:
        # A screen stops at the handoff. Confirmation runs the project's full recipe.
        settings.update({"synth.place.io_resynth": "0", "synth.route": "false"})
    inputs, tail = recipe(
        args,
        settings.keys()
        | {"synth.place.macro.seed_method", "synth.place.macro.seed_state"},
    )
    if state:
        settings["synth.place.macro.seed_state"] = str(state)
    else:
        settings["synth.place.macro.seed_method"] = name
    cmd = [exe, "synth", *inputs, "--workdir", str(work), "--result-json", str(result)]
    for k, v in settings.items():
        cmd.extend(["--set", f"{k}={v}"])
    start = time.monotonic()
    with (directory / "run.log").open("w") as log:
        rc = subprocess.run(
            cmd + tail, stdout=log, stderr=subprocess.STDOUT, check=False
        ).returncode
    row = {
        "candidate": name,
        "directory": str(directory),
        "exit_code": rc,
        "seconds": time.monotonic() - start,
    }
    if state is not None:
        row["input_state"] = str(state)
    if rc:
        if result.is_file():
            row["error"] = json.loads(result.read_text()).get("error", {})
        return row
    place = work / "synth/place"
    try:
        result_data = json.loads(result.read_text())
        if result_data["status"] != "pass":
            raise ValueError("incomplete synth")
        row["design"] = result_data["qor"]["top"]
        if macro_only:
            handoff = json.loads((place / "macro_handoff.json").read_text())
            row.update(handoff)
        else:
            qor = result_data["qor"]["place"]
            unit = {"s": 1e12, "ms": 1e9, "us": 1e6, "ns": 1e3, "ps": 1, "fs": 1e-3}[
                qor["time_unit"]
            ]
            row.update(wns_ps=qor["wns"] * unit, tns_ps=qor["tns"] * unit)
            gate = qor.get("legroute", {}).get("failure", {}).get("failed")
            row["route_gate"] = {True: "failed", False: "passed", None: "unmeasured"}[
                gate
            ]
            row["hpwl_um"] = qor.get("hpwl_um")
        if not all(finite(row[k]) for k in ("wns_ps", "tns_ps")):
            raise ValueError("unconstrained or nonfinite slack")
        if name != "free" and macro_only:
            picked = place / "macro_seed.json"
            poses = json.loads(picked.read_text())
            if not poses[0]["templates"][0]["hints"]:
                raise ValueError("empty fixed candidate")
            row["state"] = str(picked)
        row["valid"] = row.get("route_gate") != "failed"
    except (KeyError, IndexError, TypeError, ValueError, OSError) as error:
        row["error"] = str(error)
    return row


def select(exe, args, workdir, other=()):
    root = workdir.resolve() / "macro_seed"
    root.mkdir(parents=True, exist_ok=True)
    study = Path(tempfile.mkdtemp(prefix="study-", dir=root))
    report = {
        "schema_version": 1,
        "lhd": str(exe),
        "synth_args": args,
        "screen": [],
        "confirmation": [],
    }

    def measure(name, group, state=None):
        row = trial(
            exe,
            args,
            study / f"{group}-{name}",
            name,
            macro_only=group == "screen",
            state=state,
        )
        report[group].append(row)
        (study / "scores.json").write_text(json.dumps(report, indent=2) + "\n")
        print(
            group,
            name,
            row.get("wns_ps"),
            row.get("tns_ps"),
            round(row["seconds"], 2),
            flush=True,
        )
        return row

    baseline = measure("free", "screen")
    if not baseline.get("valid"):
        raise ValueError(f"free macro handoff has no comparable timing: {study}")
    for name in GENERATORS:
        measure(name, "screen")
    for i, path in enumerate(other):
        measure(f"input-{i}", "screen", path.resolve())
    return confirm_and_publish(study, report, measure)


def confirm_and_publish(study, report, measure):
    # Free macros still move in GP. Compare the fixed WNS and TNS leaders at the real
    # endpoint even when the free control leads at the handoff.
    fixed = [row for row in report["screen"] if row.get("valid") and "state" in row]
    baseline = report["screen"][0]
    winner = baseline
    finalists = []
    for group in (
        [r for r in fixed if r["candidate"] in GENERATORS],
        [r for r in fixed if r["candidate"] not in GENERATORS],
    ):
        if group:
            worst = max(group, key=lambda r: (r["wns_ps"], r["tns_ps"]))
            total = max(group, key=lambda r: (r["tns_ps"], r["wns_ps"]))
            finalists.extend([worst] if total is worst else [worst, total])
    if finalists:
        control = measure("free", "confirmation")
        if not control.get("valid"):
            raise ValueError(
                f"free final placement has no comparable timing or failed its gate: {study}"
            )
        best_slack = (control["wns_ps"], control["tns_ps"])
        for row in finalists:
            result = measure(row["candidate"], "confirmation", Path(row["state"]))
            if not result.get("valid") or result["route_gate"] != control["route_gate"]:
                continue
            slack = (result["wns_ps"], result["tns_ps"])
            if (
                slack[0] >= control["wns_ps"]
                and slack[1] >= control["tns_ps"]
                and slack > best_slack
            ):
                winner, best_slack = row, slack
    design = baseline["design"]
    if winner is baseline:
        state = [
            {
                "class": "livehd.placement.state",
                "schema_version": 1,
                "id": "macro-positions",
                "design": design,
                "automatic_reuse": False,
                "templates": [{"module": design, "hints": []}],
            }
        ]
    else:
        state = json.loads(Path(winner["state"]).read_text())
    report["selected"] = winner["candidate"]
    (study / "scores.json").write_text(json.dumps(report, indent=2) + "\n")
    # The state and its evidence are published together. Separate studies never share a scratch file.
    state[0]["selection"] = {
        "candidate": winner["candidate"],
        "scores": str(study / "scores.json"),
    }
    pending = study / "selected.tmp"
    pending.write_text(json.dumps(state, indent=2) + "\n")
    selected = study.parent / "selected.json"
    os.replace(pending, selected)
    print(
        f"selected {winner['candidate']} for {study.parent.parent}. Explicit replay: --set synth.place.macro.seed_state={selected}",
        flush=True,
    )
    return selected


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--lhd", default="bazel-bin/lhd/lhd")
    p.add_argument("--workdir", type=Path, required=True)
    p.add_argument(
        "--candidate",
        type=Path,
        action="append",
        default=[],
        help="additional absolute macro-state candidate",
    )
    p.add_argument(
        "recipe",
        nargs=argparse.REMAINDER,
        help="-- followed by the project's lhd synth arguments",
    )
    args = p.parse_args()
    if not args.recipe or args.recipe[0] != "--":
        p.error("supply the synthesis recipe after --")
    try:
        select(args.lhd, args.recipe[1:], args.workdir, args.candidate)
    except (OSError, StopIteration, ValueError) as error:
        sys.exit(str(error))


if __name__ == "__main__":
    main()
