#!/usr/bin/env python3
"""abs_ic3.py -- IC3 (rIC3) on the RTL x spec product, every candidate a property of its own.

  abs_ic3.py <top> <io.json> <out dir> -F <files.f> --props <out>,... [--asm <out>] [--hold <in>=<v>,...]
             [--engine multi-prop|ic3|bmc | --seeded] [--time-limit <s>] [--define <D>]... [--certify]

`--seeded` (the driver's mode): IC3 on the CONJUNCTION of the properties (the first is the product's
refinement conjunct `p_ok`, the rest candidate equalities and invariants: they strengthen the
property, so IC3 searches for an invariant relative to them). A counterexample is a real trace from
the start: it is replayed on Verilator (abs_sim.py --stim) and every candidate false on it is
dropped (refuted, with the trace as its witness); IC3 runs again on the rest. The loop ends when
IC3 proves the conjunction (every kept candidate holds on every reachable state of the product), when
`p_ok` itself is refuted (the point is unsound), or at the time limit. ic3.json lists the rounds,
the kept candidates and every dropped one with its witness.

A formal top instantiates the design (`<top>`, with its observer outputs) with every input free but
the held ones, and has one output per property: `bad_k` is 1 in a cycle where the assumption output
has held in every cycle so far (a register that starts at 0 records a failure) and property output
k is 0. Yosys (the rIC3 tool bundle's, with read_slang) flattens it, keeps every register as it is,
starts every register at 0 (`setundef -zero -init`: the symbolic checkers' all-zero start), drops
the design's own assertions and writes an AIGER file whose outputs are the bad states. rIC3 checks
them: `multi-prop` (default) decides every property, reusing what it learns across them, so the
candidate equalities "spec register = implementation expression" seed each other's proofs.

`--certify` (plain engines): rIC3 writes its verdict's certificate (`--cert`: the inductive invariant
of a safe run, the witness of an unsafe one) and `certifaiger-check` checks it against the AIGER
model; ic3.json records `certified` (certifaiger.log its output).

Per property the result is `proved` (no reachable state violates it: an invariant of the product),
`refuted` (a trace from the start violates it), or `unknown` (time limit). This is untrusted search:
a proved candidate still goes through Houdini (`sym_verify conj: houdini`) and the refinement
check (`sym_refmap`). Writes <out>/ic3_top.sv, build.ys, prod.aig, ric3.log and ic3.json
({"props": {name: verdict}, "wall_s", "maxrss_mb", "aiger"}).
"""
import json
import os
import re
import subprocess
import sys
import time

RIC3_TOOLS = os.environ.get("RIC3_TOOLS", os.path.expanduser("~/.local/opt/ric3-tools"))


def parse_witness(text, aim):
    """rIC3's AIGER witness (`--cex`) as rows of input values by name (the .aim map)."""
    imap = {}
    for l in open(aim):
        w = l.split()
        if len(w) >= 4 and w[0] == "input":
            imap[int(w[1])] = (int(w[2]), w[3])
    lines = [l.strip() for l in text.splitlines()]
    try:
        k = max(i for i, l in enumerate(lines) if re.fullmatch(r"b\d+", l))
    except ValueError:
        return None
    steps = []
    for l in lines[k + 2:]:
        if l == ".":
            break
        if not re.fullmatch(r"[01]+", l):
            break
        row = {}
        for i, ch in enumerate(l):
            if i in imap:
                b, n = imap[i]
                row[n] = row.get(n, 0) | (int(ch) << b)
        steps.append(row)
    return steps


def seeded(argv_rest, top, io, out, files, props, asm, holds, tl, defs):
    """IC3 on the conjunction of the candidates; each counterexample (a real trace from the start)
    is replayed on Verilator (abs_sim.py --stim) and drops every candidate it violates; the loop
    ends when IC3 proves the conjunction (every kept candidate is an invariant of the product), when
    the refinement conjunct itself is violated, or at the time limit."""
    here = os.path.dirname(os.path.abspath(__file__))
    cur, drops, rounds = list(props), {}, []
    j = json.load(open(io))
    names = [p["name"] for p in sorted(j["inputs"], key=lambda p: p["ordinal"])]
    t0 = time.time()
    for rnd in range(1, 200):
        d = os.path.join(out, f"r{rnd}")
        build(top, io, d, files, ["__all__"], asm, holds, defs, conj=cur)
        cmd = ["/usr/bin/time", "-f", "%e %M", "-o", os.path.join(d, "ric3.time"), os.path.join(RIC3_TOOLS, "bin", "ric3"),
               "check", "--cex", os.path.join(d, "prod.aig"), "ic3", "--time-limit", tl]
        with open(os.path.join(d, "ric3.log"), "w") as f:
            subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT)
        text = open(os.path.join(d, "ric3.log")).read()
        wall = float(open(os.path.join(d, "ric3.time")).read().split()[-2])
        if re.search(r"^Satisfied", text, re.M):
            rounds.append({"round": rnd, "result": "proved", "wall_s": wall, "props": len(cur)})
            break
        if not re.search(r"^Violated", text, re.M):
            rounds.append({"round": rnd, "result": "unknown", "wall_s": wall, "props": len(cur)})
            break
        steps = parse_witness(text, os.path.join(d, "prod.aim"))
        stim = os.path.join(d, "witness.tsv")
        with open(stim, "w") as f:
            f.write("cycle\t" + "\t".join(names) + "\n")
            for c, row in enumerate(steps or []):
                f.write(f"{c}\t" + "\t".join(str(row.get(n, 0)) for n in names) + "\n")
        env = dict(os.environ)
        r = subprocess.run([sys.executable, "-I", os.path.join(here, "abs_sim.py"), top, io, os.path.join(d, "replay"),
                            "-F", files, "--stim", stim, "--watch", ",".join(cur)] +
                           (["--hold", ",".join(f"{k}={v}" for k, v in holds.items())] if holds else []),
                           capture_output=True, text=True, env=env)
        sj = json.load(open(os.path.join(d, "replay", "sim.json")))
        fz = sj["first_zero"]
        last = len(steps or []) - 1
        bad = [p for p in cur if fz.get(p) is not None and fz[p] <= last]
        rounds.append({"round": rnd, "result": "counterexample", "wall_s": wall, "props": len(cur), "steps": len(steps or []),
                       "dropped": bad, "witness": stim})
        if not bad:
            rounds[-1]["result"] = "counterexample not replayed"
            break
        for p in bad:
            drops[p] = {"round": rnd, "witness": stim, "cycle": fz[p]}
        cur = [p for p in cur if p not in bad]
        if props[0] in bad or not cur:
            break
    res = {"mode": "seeded", "rounds": rounds, "kept": cur if rounds and rounds[-1]["result"] == "proved" else [],
           "dropped": drops, "unknown": cur if rounds and rounds[-1]["result"] != "proved" else [],
           "wall_s": round(time.time() - t0, 2)}
    json.dump(res, open(os.path.join(out, "ic3.json"), "w"), indent=1)
    print(json.dumps({"rounds": len(rounds), "last": rounds[-1]["result"] if rounds else None, "kept": len(res["kept"]),
                      "dropped": len(drops), "wall_s": res["wall_s"]}))
    return 0


def build(top, io, out, files, props, asm, holds, defs, conj=None):
    """The formal top and its AIGER file: one bad output per property, or (conj) one bad output for
    the conjunction of `conj`."""
    os.makedirs(out, exist_ok=True)
    j = json.load(open(io))
    ins = [(p["name"], p["width"]) for p in sorted(j["inputs"], key=lambda p: p["ordinal"])]
    clk = next(n for n, _ in ins if n in ("clk_i", "clk"))
    free = [(n, w) for n, w in ins if n != clk and n not in holds]
    outs = list(conj) if conj is not None else props
    nb = 1 if conj is not None else len(props)
    L = ["// abs_ic3.py: the formal top (its outputs are bad states)", "module abs_ic3_top (", f"  input {clk},"]
    L += [f"  input {'' if w == 1 else f'[{w - 1}:0] '}{n}," for n, w in free]
    L.append(",\n".join(f"  output bad_{k}" for k in range(nb)))
    L.append(");")
    conns = [f".{clk}({clk})"] + [f".{n}({n})" for n, _ in free] + [f".{n}({int(v, 0)})" for n, v in holds.items()]
    for o in sorted(set(outs + ([asm] if asm else []))):
        L.append(f"  wire w_{o};")
        conns.append(f".{o}(w_{o})")
    L.append(f"  {top} u_dut ({', '.join(conns)});")
    L.append("  reg env_bad_q;")
    env = f"w_{asm}" if asm else "1'b1"
    L.append(f"  always @(posedge {clk}) env_bad_q <= env_bad_q || !{env};")
    if conj is not None:
        L.append(f"  assign bad_0 = !env_bad_q && {env} && !({' && '.join('w_' + p for p in conj)});")
    else:
        for k, p in enumerate(props):
            L.append(f"  assign bad_{k} = !env_bad_q && {env} && !w_{p};")
    L.append("endmodule")
    open(os.path.join(out, "ic3_top.sv"), "w").write("\n".join(L) + "\n")
    ys = [" ".join(["read_slang", "-F", files, os.path.join(out, "ic3_top.sv"), "--top", "abs_ic3_top",
                    "--ignore-assertions"] + [f"-D{d}" for d in defs]),
          "hierarchy -check -top abs_ic3_top", "proc", "flatten", "opt_clean",
          "opt_dff -nodffe -nosdff -keepdc", "memory -nordff", "async2sync", "setundef -zero -init",
          "chformal -remove", "setundef -undriven -zero", "opt_clean", "dffunmap", "techmap", "opt_clean",
          "dffunmap", "aigmap", "opt_clean", f"write_aiger -zinit -map {out}/prod.aim {out}/prod.aig"]
    open(os.path.join(out, "build.ys"), "w").write("\n".join(ys) + "\n")
    r = subprocess.run([os.path.join(RIC3_TOOLS, "bin", "yosys"), "-q", "-l", os.path.join(out, "yosys.log"), "-s",
                        os.path.join(out, "build.ys")], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"abs_ic3: yosys failed (see {out}/yosys.log)\n{r.stdout[-1500:]}{r.stderr[-1500:]}")


def main(argv):
    if len(argv) < 4:
        print(__doc__, file=sys.stderr)
        return 2
    top, io, out = argv[1], argv[2], argv[3]
    files, props, asm, holds, engine, tl, defs = None, [], None, {}, "multi-prop", "600", []
    certify = "--certify" in argv
    argv = [a for a in argv if a != "--certify"]
    i = 4
    while i < len(argv):
        a = argv[i]
        if a == "-F":
            files = argv[i + 1]
        elif a == "--props":
            props = [p for p in argv[i + 1].split(",") if p]
        elif a == "--asm":
            asm = argv[i + 1]
        elif a == "--hold":
            holds.update(dict(x.split("=") for x in argv[i + 1].split(",")))
        elif a == "--engine":
            engine = argv[i + 1]
        elif a == "--time-limit":
            tl = argv[i + 1]
        elif a == "--define":
            defs.append(argv[i + 1])
        elif a == "--seeded":
            engine = "seeded"
            i -= 1
        i += 2
    os.makedirs(out, exist_ok=True)
    if engine == "seeded":
        return seeded(argv, top, io, out, files, props, asm, holds, tl, defs)
    if engine == "seeded":
        return seeded(argv, top, io, out, files, props, asm, holds, tl, defs)
    j = json.load(open(io))
    ins = [(p["name"], p["width"]) for p in sorted(j["inputs"], key=lambda p: p["ordinal"])]
    clk = next(n for n, _ in ins if n in ("clk_i", "clk"))
    free = [(n, w) for n, w in ins if n != clk and n not in holds]
    L = ["// abs_ic3.py: the formal top (one output per property: its bad state)",
         "module abs_ic3_top (", f"  input {clk},"]
    L += [f"  input {'' if w == 1 else f'[{w - 1}:0] '}{n}," for n, w in free]
    L.append(",\n".join(f"  output bad_{k}" for k in range(len(props))))
    L.append(");")
    conns = [f".{clk}({clk})"] + [f".{n}({n})" for n, _ in free] + [f".{n}({int(v, 0)})" for n, v in holds.items()]
    for o in sorted(set(props + ([asm] if asm else []))):
        L.append(f"  wire w_{o};")
        conns.append(f".{o}(w_{o})")
    L.append(f"  {top} u_dut ({', '.join(conns)});")
    L.append("  reg env_bad_q;")
    env = f"w_{asm}" if asm else "1'b1"
    L.append(f"  always @(posedge {clk}) env_bad_q <= env_bad_q || !{env};")
    for k, p in enumerate(props):
        L.append(f"  assign bad_{k} = !env_bad_q && {env} && !w_{p};")
    L.append("endmodule")
    open(os.path.join(out, "ic3_top.sv"), "w").write("\n".join(L) + "\n")
    ys = [" ".join(["read_slang", "-F", files, os.path.join(out, "ic3_top.sv"), "--top", "abs_ic3_top",
                    "--ignore-assertions"] + [f"-D{d}" for d in defs]),
          "hierarchy -check -top abs_ic3_top", "proc", "flatten", "opt_clean",
          "opt_dff -nodffe -nosdff -keepdc", "memory -nordff", "async2sync", "setundef -zero -init",
          "chformal -remove", "setundef -undriven -zero", "opt_clean", "dffunmap", "techmap", "opt_clean",
          "dffunmap", "aigmap", "opt_clean", f"write_aiger -zinit -map {out}/prod.aim {out}/prod.aig"]
    open(os.path.join(out, "build.ys"), "w").write("\n".join(ys) + "\n")
    t0 = time.time()
    r = subprocess.run([os.path.join(RIC3_TOOLS, "bin", "yosys"), "-q", "-l", os.path.join(out, "yosys.log"), "-s",
                        os.path.join(out, "build.ys")], capture_output=True, text=True)
    if r.returncode:
        print(f"abs_ic3: yosys failed (see {out}/yosys.log)\n{r.stdout[-1500:]}{r.stderr[-1500:]}")
        return 3
    hdr = open(os.path.join(out, "prod.aig"), "rb").readline().decode().strip()
    cmd = ["/usr/bin/time", "-f", "%e %M", "-o", os.path.join(out, "ric3.time"), os.path.join(RIC3_TOOLS, "bin", "ric3"),
           "check", os.path.join(out, "prod.aig"), engine]
    if engine != "bmc":
        cmd += ["--time-limit", tl]
    else:
        cmd += ["--end", tl]
    if certify:
        # the verdict's certificate (a safe run's inductive invariant, an unsafe run's witness),
        # checked below by certifaiger
        cmd[cmd.index("check") + 1:cmd.index("check") + 1] = ["--cert", os.path.join(out, "cert.aig")]
    with open(os.path.join(out, "ric3.log"), "w") as f:
        subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT)
    text = open(os.path.join(out, "ric3.log")).read()
    verdict = {}
    # rIC3 prints one line per property: "<k>: safe|unsafe|unknown" (multi-prop), or one result
    for m in re.finditer(r"(?:property|prop)?\s*(\d+)\s*[:=]\s*(safe|unsafe|unknown|proved|failed)", text, re.I):
        k = int(m.group(1))
        if k < len(props):
            verdict[props[k]] = {"safe": "proved", "proved": "proved", "unsafe": "refuted", "failed": "refuted"}.get(
                m.group(2).lower(), "unknown")
    if not verdict and len(props) == 1:
        verdict[props[0]] = "proved" if re.search(r"\bsafe\b|\bproved\b", text, re.I) and not re.search(r"unsafe", text, re.I) \
            else ("refuted" if re.search(r"unsafe", text, re.I) else "unknown")
    try:
        wall, rss = open(os.path.join(out, "ric3.time")).read().split()[-2:]
    except Exception:
        wall, rss = str(time.time() - t0), "0"
    res = {"props": {p: verdict.get(p, "unknown") for p in props}, "wall_s": float(wall), "maxrss_mb": int(rss) // 1024,
           "aiger": hdr, "engine": engine}
    if certify:
        cert = os.path.join(out, "cert.aig")
        ok = False
        if os.path.exists(cert):
            r = subprocess.run([os.path.join(RIC3_TOOLS, "bin", "certifaiger-check"), os.path.join(out, "prod.aig"), cert],
                               capture_output=True, text=True, env=dict(os.environ, TMPDIR=out))
            open(os.path.join(out, "certifaiger.log"), "w").write(r.stdout + r.stderr)
            ok = r.returncode == 0 and "valid witness" in r.stdout
        res["certified"] = ok
    json.dump(res, open(os.path.join(out, "ic3.json"), "w"), indent=1)
    c = {}
    for v in res["props"].values():
        c[v] = c.get(v, 0) + 1
    print(json.dumps({"aiger": hdr, "wall_s": res["wall_s"], "counts": c}))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
