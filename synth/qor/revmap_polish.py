#!/usr/bin/env python3
"""Polish kept cases: determinism, LEC, best-of-variants reference.

Usage: python3 synth/qor/revmap_polish.py CASE_LIST JOBS LOG.jsonl
CASE_LIST names one kept search case directory per line. Each case gets
final_ref.v, the best mapping among the reference and the BSYN option variants,
and polish.json. Set CELLS_LG to a `lhd pass liberty gensim` output for LIB.
"""

import json
import os
import shutil
import subprocess
import sys
from multiprocessing import Pool
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import revmap_search as gen  # noqa: E402

LHD = gen.LHD
LIB = gen.LIB
CELLS_LG = Path(os.environ.get("CELLS_LG", "revmap_cells_lg")).resolve()

VARIANTS = {
    "xag": ["--set", "pass.backsynth.topology=xag"],
    "aig": ["--set", "pass.backsynth.topology=aig"],
    "cellw": ["--set", "synth.backsynth.cell_work=1000000"],
    "nocov": ["--set", "synth.covers=false"],
    "usyn": ["--set", "synth.mapper=usyn"],
    "exp1": ["--set", "synth.backsynth.delay_exponent=1"],
}


def synth(wd, tag, src, extra, ref=False):
    args = ["synth", src, "--top", "top", "--workdir", wd / f"p_{tag}", "--result-json", wd / f"p_{tag}.json", "-q",
            "--set", f"synth.liberty={LIB}", "--set", f"synth.sdc={wd / 'top.sdc'}", "--emit", f"verilog:{wd / f'p_{tag}.v'}",
            *extra]
    if ref:
        args += ["--set", "compile.slang.liberty_cells=true", "--set", "synth.input_mapped=true"]
    p = subprocess.run([LHD, *map(str, args)], capture_output=True, text=True, timeout=600)
    if p.returncode:
        return None
    d = json.loads((wd / f"p_{tag}.json").read_text())["qor"]["sta"]["designs"][0]
    if "wns" not in d:
        return None
    period = list(d["setup_summary"]["clock_periods_ps"].values())[0] / 1000.0
    delay = period - d["wns"]
    return {"area": d["area"], "delay": delay, "cells": d["cells"], "adp2": d["area"] * delay * delay}


def lec(wd, impl):
    rj = wd / "lec.json"
    p = subprocess.run([LHD, "lec", "--impl", f"verilog:{impl}", "--ref", str(wd / "top.prp"), "--top", "top",
                        "--lib", f"lg:{CELLS_LG}", "--set", "formal.effort=proof", "--workdir", str(wd / "p_lec"),
                        "--result-json", str(rj), "-q"], capture_output=True, text=True, timeout=600)
    try:
        return json.loads(rj.read_text())["lec"]["verdict"]
    except Exception:
        return "error:" + p.stderr[-200:]


def polish(case):
    wd = Path(case)
    ref = synth(wd, "ref", wd / "best_ref.v", [], ref=True)
    if not ref:
        return {"case": case, "error": "ref"}
    d1 = synth(wd, "def1", wd / "top.prp", [])
    d2 = synth(wd, "def2", wd / "top.prp", [])
    if not d1 or not d2:
        return {"case": case, "error": "def"}
    det = abs(d1["adp2"] - d2["adp2"]) <= 1e-12 * max(1.0, d1["adp2"])
    var = {}
    best_src, best = wd / "p_ref.v", ref
    for k, extra in VARIANTS.items():
        r = synth(wd, k, wd / "top.prp", extra)
        var[k] = r
        if r and r["adp2"] < best["adp2"] * 0.999:
            m = synth(wd, f"adopt_{k}", wd / f"p_{k}.v", [], ref=True)
            if m and m["adp2"] < best["adp2"] * 0.999:
                best, best_src = m, wd / f"p_adopt_{k}.v"
    shutil.copy(best_src, wd / "final_ref.v")
    verdict = lec(wd, wd / "final_ref.v")
    res = {"case": case, "ref0": ref, "final": best, "def": d1, "det": det, "variants": var,
           "ratio": d1["adp2"] / best["adp2"], "lec": verdict, "improved_by": best_src.name}
    (wd / "polish.json").write_text(json.dumps(res, indent=1))
    return res


if __name__ == "__main__":
    cases = [l.strip() for l in open(sys.argv[1])]
    with Pool(int(sys.argv[2])) as pool, open(sys.argv[3], "w") as log:
        for r in pool.imap_unordered(polish, cases):
            log.write(json.dumps(r) + "\n")
            log.flush()
