#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Generate small registered logic and ware designs. Optionally run all four RC stages."""
import argparse
import csv
from pathlib import Path
import re
import subprocess
import sys

from wire_fit import block


def design(value):
    spec = re.fullmatch(r"(logic|add|mul|rf)([1-9][0-9]*)", value)
    if not spec or int(spec[2]) < 2:
        raise argparse.ArgumentTypeError("expected logic, add, mul or rf followed by width >= 2")
    return spec[1], int(spec[2])


def run_lhd(cmd, folder):
    log = folder / "lhd.log"
    with log.open("w") as out:
        result = subprocess.run([*cmd, "--diag-fmt", "pretty"], stdout=out, stderr=subprocess.STDOUT)
    if result.returncode:
        sys.exit(f"lhd failed. See {log}\n{log.read_text()[-1500:]}")


def totals(folder):
    # LiveHD emits each routed DEF net on one line. Use the delivered net
    # names in errors.csv, so clock classification survives buffer insertion.
    with (folder / "synth/route/routed.def").open() as f:
        clocks = {line.split()[1] for line in f if line.startswith("- ") and " + USE CLOCK" in line}
    with (folder / "errors.csv").open() as f:
        rows = list(csv.DictReader(f))
    for stage in ("synth", "place", "gr"):
        for kind in ("clock", "signal"):
            matches = [r for r in rows if r["stage"] == stage and (r["net"] in clocks) == (kind == "clock")]
            if not matches:
                continue
            result = [folder.name, stage, kind, len(matches)]
            for unit in ("ff", "ohm"):
                pred, dr = [sum(float(r[f"{key}_{unit}"]) for r in matches) for key in ("pred", "dr")]
                result.extend([pred, dr, pred / dr if dr else ""])
            yield result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workdir", type=Path)
    parser.add_argument("--blocks", nargs="+", type=design, default=[design("logic8"), design("add8")])
    parser.add_argument("--run", action="store_true", help="generate rules unless supplied, run lhd and compare SPEFs")
    parser.add_argument("--lhd", default="bazel-bin/lhd/lhd")
    parser.add_argument("--mapper", choices=("bsyn", "usyn", "abc"), help="override the lhd mapper")
    parser.add_argument("--liberty")
    parser.add_argument("--lef", help="comma-separated technology and cell LEFs")
    parser.add_argument("--wire-rc", help="set_layer_rc file")
    parser.add_argument("--rcx-rules", help="existing rules or an empty string to disable rules")
    args = parser.parse_args(argv)
    if bool(args.liberty) != bool(args.lef):
        parser.error("supply both --liberty and --lef for a custom technology")
    work = args.workdir
    work.mkdir(parents=True, exist_ok=True)
    cases = []
    for kind, bits in args.blocks:
        folder = work / f"{kind}{bits}"
        folder.mkdir(exist_ok=True)
        rtl, sdc = folder / "m.v", folder / "m.sdc"
        rtl.write_text(block(kind, bits))
        sdc.write_text("create_clock -name clk -period 5 [get_ports clk]\n")
        print(f"Generated {rtl} and {sdc} (top m)", flush=True)
        cases.append((folder, rtl, sdc))
    if not args.run:
        return

    base = Path("bazel-bin/tech/lhdfake2n/base")
    lib = args.liberty or base / "cells.lib"
    lefs = args.lef or f"{base}/tech.lef,{base}/cells.lef"
    cmd = [args.lhd, "synth", "-q", "--set", f"synth.liberty={lib}", "--set", f"synth.lef={lefs}"]
    if args.wire_rc:
        cmd.extend(["--set", f"synth.wire_rc={args.wire_rc}"])
    rules = args.rcx_rules
    if rules is None:
        rules = work / "derived.rules"
        if rules.exists():
            parser.error(f"{rules} already exists. Use --rcx-rules {rules} to reuse it or choose a new directory")
        run_lhd([*cmd, "--emit", f"rcx-rules:{rules}"], work)
    compare = Path(__file__).absolute().parents[1] / "bsyn/compare_spef.py"
    if args.mapper:
        cmd.extend(["--set", f"synth.mapper={args.mapper}"])
    for folder, rtl, sdc in cases:
        print(f"Comparing {folder.name}", flush=True)
        flow = [*cmd, rtl, "--top", "m", "--workdir", folder, "--set", f"synth.sdc={sdc}",
                "--set", f"synth.rcx_rules={rules}", "--set", "synth.memory=flops",
                "--set", "synth.place=true", "--set", "synth.route=true"]
        paths = []
        for stage in ("map", "place", "gr", "dr"):
            paths.append(folder / f"{stage}.spef")
            flow.extend(["--set", f"synth.{stage}.spef={paths[-1]}"])
        run_lhd(flow, folder)
        findings = folder / "synth/route/findings.tsv"
        report = [sys.executable, compare, *paths, "--csv", folder / "errors.csv"]
        if findings.is_file():
            report.extend(["--findings", findings])
        summary = subprocess.check_output(report, text=True)
        (folder / "comparison.txt").write_text(summary)
        print(summary, end="")
    with (work / "summary.csv").open("w", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(["block", "stage", "kind", "nets", "pred_ff", "dr_ff", "c_ratio", "pred_ohm", "dr_ohm", "r_ratio"])
        for folder, _, _ in cases:
            writer.writerows(totals(folder))
    print(f"Clock and signal totals in {work / 'summary.csv'}")


if __name__ == "__main__":
    main()
