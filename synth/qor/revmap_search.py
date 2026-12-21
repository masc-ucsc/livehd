#!/usr/bin/env python3
"""Reverse synthesis map search: random lhdfake2n netlists -> Pyrope -> BSYN, keep the losers.

Usage from the repository root after building //lhd and //tech/lhdfake2n:base:
  OUT=/path/to/runs python3 synth/qor/revmap_search.py FIRST_SEED COUNT JOBS
Environment: LHD (lhd binary), LIB (Liberty), OUT (run directory), TOL (keep margin).
A kept case directory holds ref.v, top.prp, top.sdc, best_ref.v and result.json.
"""

import json
import os
import random
import re
import shutil
import subprocess
import sys
from multiprocessing import Pool
from pathlib import Path

LHD = os.path.abspath(os.environ.get("LHD", "bazel-bin/lhd/lhd"))
LIB = Path(os.environ.get("LIB", "bazel-bin/tech/lhdfake2n/base/cells.lib")).resolve()
OUT = Path(os.environ.get("OUT", "revmap_search")).resolve()
TOL = float(os.environ.get("TOL", "0.03"))


def parse_lib(path):
    text = path.read_text()
    cells = {}
    for m in re.finditer(r"^cell\((\w+)\) \{", text, re.M):
        name = m.group(1)
        start = m.end()
        depth, i = 1, start
        while depth:
            depth += {"{": 1, "}": -1}.get(text[i], 0)
            i += 1
        body = text[start:i]
        if "dont_use : true" in body or "ff(" in body or "latch(" in body:
            continue
        area = float(re.search(r"area : ([0-9.]+)", body).group(1))
        ins, outs = [], {}
        for pm in re.finditer(r"pin\((\w+)\) \{\s*direction : (\w+);(?:\s*function : \"([^\"]+)\")?", body):
            pin, d, fn = pm.groups()
            if d == "input":
                ins.append(pin)
            elif d == "output" and fn:
                outs[pin] = fn
        if not ins or not outs:
            continue
        cells[name] = {"area": area, "ins": ins, "outs": outs}
    return cells


CELLS = parse_lib(LIB)
INV = [c for c in CELLS if list(CELLS[c]["outs"].values()) == ["!A"] and len(CELLS[c]["ins"]) == 1]
BUF = [c for c in CELLS if list(CELLS[c]["outs"].values()) == ["A"] and len(CELLS[c]["ins"]) == 1]
LOGIC = [c for c in CELLS if c not in INV and c not in BUF]
COMPLEX = [c for c in LOGIC if c.startswith(("AOI", "OAI", "MUX", "XOR3", "XNOR3", "FA", "HA", "XOR4", "XNOR4"))]
WIDE = [c for c in LOGIC if re.search(r"[468]$", c)]


def pyrope_expr(fn, binding):
    expr = fn.replace("!", "~")
    return re.sub(r"\b([A-Z]+)\b", lambda m: binding[m.group(1)], expr)


class Netlist:
    def __init__(self, rng, family):
        self.rng = rng
        self.family = family
        self.inputs = []
        self.cells = []  # (inst, master, {pin: net}, {outpin: net})
        self.readers = {}

    def build(self):
        rng = self.rng
        fam = self.family
        nin = rng.randint(3, 9)
        self.inputs = [f"i{k}" for k in range(nin)]
        avail = list(self.inputs)
        ncell = rng.randint(2, 10)
        if fam == "complex":
            pool = COMPLEX + LOGIC
        elif fam == "wide":
            pool = WIDE + LOGIC
        elif fam in ("load", "fanout"):
            pool = LOGIC + INV + BUF
        else:
            pool = LOGIC + LOGIC + INV
        nid = 0
        for k in range(ncell):
            master = rng.choice(pool)
            ins = CELLS[master]["ins"]
            if len(ins) > len(avail):
                continue
            # prefer recent signals so the netlist has depth
            weights = [1.0 + 2.0 * (j / max(1, len(avail) - 1)) for j in range(len(avail))]
            picks = []
            cand = list(range(len(avail)))
            for _ in ins:
                j = rng.choices(cand, weights=[weights[c] for c in cand])[0]
                cand.remove(j)
                picks.append(avail[j])
            pins = dict(zip(ins, picks))
            outs = {}
            for op in CELLS[master]["outs"]:
                outs[op] = f"n{nid}"
                nid += 1
            self.cells.append((f"g{k}", master, pins, outs))
            for net in picks:
                self.readers[net] = self.readers.get(net, 0) + 1
            avail.extend(outs.values())
        if fam == "fanout" and self.cells:
            # one driver feeds several extra outputs
            net = rng.choice([o for c in self.cells for o in c[3].values()])
            for k in range(rng.randint(3, 8)):
                m = rng.choice(INV + ["NAND2", "NOR2", "AND2"])
                ins = CELLS[m]["ins"]
                pins = {ins[0]: net}
                for p in ins[1:]:
                    pins[p] = rng.choice(self.inputs)
                out = f"n{nid}"
                nid += 1
                self.cells.append((f"f{k}", m, pins, {"Y": out}))
                for x in pins.values():
                    self.readers[x] = self.readers.get(x, 0) + 1
        used = {n for c in self.cells for n in c[2].values()}
        self.inputs = [i for i in self.inputs if i in used]
        self.outputs = [o for c in self.cells for o in c[3].values() if o not in self.readers]
        # a few internal nets also observed
        extra = [o for c in self.cells for o in c[3].values() if o in self.readers]
        rng.shuffle(extra)
        self.outputs += extra[: rng.randint(0, 1)]
        return len(self.cells) >= 2 and self.outputs and len(self.inputs) >= 2

    def verilog(self):
        ports = [f"input {i}" for i in self.inputs] + [f"output {o}" for o in self.outputs]
        lines = [f"module top({', '.join(ports)});"]
        nets = [o for c in self.cells for o in c[3].values() if o not in self.outputs]
        if nets:
            lines.append(f"wire {', '.join(nets)};")
        for inst, m, pins, outs in self.cells:
            conn = ",".join(f".{p}({n})" for p, n in list(pins.items()) + list(outs.items()))
            lines.append(f"{m} {inst}({conn});")
        lines.append("endmodule")
        return "\n".join(lines) + "\n"

    def pyrope(self):
        args = ", ".join(f"{i}:U1" for i in self.inputs)
        rets = ", ".join(f"{o}_q:U1" for o in self.outputs)
        lines = [f"comb top({args}) -> ({rets}) {{"]
        for inst, m, pins, outs in self.cells:
            for op, net in outs.items():
                lines.append(f"  const {net}:U1 = {pyrope_expr(CELLS[m]['outs'][op], pins)}")
        for o in self.outputs:
            lines.append(f"  {o}_q = {o}")
        lines.append("}")
        return "\n".join(lines) + "\n"

    def sdc_extra(self):
        rng = self.rng
        fam = self.family
        out = []
        if fam == "skew" or rng.random() < 0.3:
            for i in self.inputs:
                out.append(f"set_input_delay -clock virtual {rng.choice([0, 0, 0.01, 0.02, 0.04, 0.06]):.3f} [get_ports {i}]")
        else:
            out.append("set_input_delay -clock virtual 0 [all_inputs]")
        if rng.random() < 0.3:
            for o in self.outputs:
                out.append(f"set_output_delay -clock virtual {rng.choice([0, 0, 0.01, 0.03]):.3f} [get_ports {o}_q]")
        else:
            out.append("set_output_delay -clock virtual 0 [all_outputs]")
        if fam == "load" or rng.random() < 0.3:
            for o in self.outputs:
                out.append(f"set_load {rng.choice([0.001, 0.004, 0.008, 0.016, 0.032]):.4f} [get_ports {o}_q]")
        if fam == "drive" or rng.random() < 0.2:
            out.append(f"set_driving_cell -lib_cell {rng.choice(INV + BUF)} [all_inputs]")
        elif rng.random() < 0.2:
            out.append(f"set_input_transition {rng.choice([0.01, 0.03, 0.06]):.3f} [all_inputs]")
        return out


def run(args, cwd):
    p = subprocess.run([LHD, *map(str, args)], cwd=cwd, capture_output=True, text=True, timeout=600)
    return p


def measure(kind, src, sdc, wd, emit, mapped=False):
    common = ["--top", "top", "--workdir", wd / f"w_{kind}", "--result-json", wd / f"{kind}.json", "-q",
              "--set", f"synth.liberty={LIB}", "--set", f"synth.sdc={sdc}", "--emit", f"verilog:{emit}"]
    if mapped:
        common += ["--set", "compile.slang.liberty_cells=true", "--set", "synth.input_mapped=true"]
    p = run(["synth", src, *common], wd)
    if p.returncode:
        return None, p.stderr[-600:]
    j = json.loads((wd / f"{kind}.json").read_text())
    d = j["qor"]["sta"]["designs"][0]
    if "wns" not in d:
        return None, "trivial"
    period = list(d["setup_summary"]["clock_periods_ps"].values())[0] / 1000.0
    delay = period - d["wns"]
    return {"area": d["area"], "delay": delay, "cells": d["cells"], "adp2": d["area"] * delay * delay}, None


def write_sdc(path, period, extra):
    path.write_text(f"create_clock -name virtual -period {period:.4f}\n" + "\n".join(extra) + "\n")


def attempt(seed):
    rng = random.Random(seed)
    fam = rng.choice(["random", "complex", "wide", "load", "fanout", "skew", "drive"])
    nl = Netlist(rng, fam)
    if not nl.build():
        return None
    wd = OUT / f"s{seed}"
    shutil.rmtree(wd, ignore_errors=True)
    wd.mkdir(parents=True)
    extra = nl.sdc_extra()
    (wd / "ref.v").write_text(nl.verilog())
    (wd / "top.prp").write_text(nl.pyrope())
    # out ports in Verilog are o, Pyrope adds _q: rename Verilog outputs to match
    v = nl.verilog()
    for o in nl.outputs:
        v = re.sub(rf"\b{o}\b", f"{o}_q", v)
    (wd / "ref.v").write_text(v)
    sdc = wd / "top.sdc"
    write_sdc(sdc, 1.0, extra)
    ref, err = measure("ref0", "ref.v", sdc, wd, wd / "ref0_out.v", mapped=True)
    if not ref:
        return {"seed": seed, "fam": fam, "error": "ref", "msg": err}
    refsrc = wd / "ref0_out.v"
    history = []
    for it in range(3):
        period = max(0.005, round(ref["delay"] + 0.0005, 3))
        write_sdc(sdc, period, extra)
        ref, err = measure(f"ref{it+1}", refsrc, sdc, wd, wd / f"ref{it+1}_out.v", mapped=True)
        if not ref:
            return {"seed": seed, "fam": fam, "error": "ref", "msg": err}
        syn, err = measure(f"syn{it}", "top.prp", sdc, wd, wd / f"syn{it}_out.v")
        if not syn:
            if err == "trivial":
                shutil.rmtree(wd, ignore_errors=True)
                return {"seed": seed, "fam": fam, "keep": False, "trivial": True}
            return {"seed": seed, "fam": fam, "error": "syn", "msg": err}
        history.append({"period": period, "ref": ref, "syn": syn})
        if syn["adp2"] <= ref["adp2"] * (1 + TOL):
            if syn["adp2"] < ref["adp2"] * (1 - TOL):
                refsrc = wd / f"syn{it}_out.v"  # synthesis found better: adopt it and retry
                ref, err = measure(f"adopt{it}", refsrc, sdc, wd, wd / f"adopt{it}_out.v", mapped=True)
                if not ref:
                    return {"seed": seed, "fam": fam, "error": "adopt", "msg": err}
                refsrc = wd / f"adopt{it}_out.v"
                continue
            shutil.rmtree(wd, ignore_errors=True)
            return {"seed": seed, "fam": fam, "keep": False, "history": history}
        # synthesis lost: keep
        (wd / "best_ref.v").write_text((wd / f"ref{it+1}_out.v").read_text())
        res = {"seed": seed, "fam": fam, "keep": True, "history": history,
               "ratio": syn["adp2"] / ref["adp2"]}
        (wd / "result.json").write_text(json.dumps(res, indent=1))
        return res
    shutil.rmtree(wd, ignore_errors=True)
    return {"seed": seed, "fam": fam, "keep": False, "history": history}


if __name__ == "__main__":
    start, count, jobs = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
    OUT.mkdir(parents=True, exist_ok=True)
    with Pool(jobs) as pool, open(OUT / f"log_{start}.jsonl", "w") as log:
        for r in pool.imap_unordered(attempt, range(start, start + count)):
            if r is None:
                continue
            log.write(json.dumps(r) + "\n")
            log.flush()
            if r.get("keep"):
                print(f"KEEP seed={r['seed']} fam={r['fam']} ratio={r['ratio']:.3f}", flush=True)
            elif r.get("error"):
                print(f"ERR seed={r['seed']} {r['error']}: {r['msg'][-200:]}", flush=True)
