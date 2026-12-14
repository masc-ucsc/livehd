#!/usr/bin/env python3
"""abs_sim.py -- the cheap oracle: random simulation of a design (falsify only, and mining).

  abs_sim.py <top> <io.json> <out dir> <source.sv|-F list>... [--cycles N] [--seed S] [--tries T]
             [--hold <in>=<v>,...] [--asm <out>] [--prop <out>] [--record <cond>:<out>,...]...

Builds the design with Verilator (every register 0 at the start, as the symbolic checkers' all-zero
start; no reset cycle) and runs it for N cycles on random inputs. Each cycle draws every input at
random (the `--hold` inputs keep their value); when `--asm <out>` is given, a draw whose assumption
output is 0 is drawn again, up to T times (the assumption is a function of the state and the
inputs, as `sym_verify asm:` reads it). The run stops at the first cycle where `--prop <out>` is 0: a
real trace from the start that violates the property (a refutation, falsify only: no verdict
otherwise). `--watch <out>,...` reports, per output, the first cycle it is 0 (a candidate invariant or
equality that a real trace refutes). `--record <cond>:<out>,...` records the named outputs in every cycle whose output
`<cond>` is nonzero (the values a candidate constant or relation is mined from).

`--master <json>` drives the inputs as a protocol-respecting master instead of independently at
random (`master_code`): per `hold` channel the valid/ready handshake rule (a valid not yet accepted
stays 1 with the same payload, its payload drawn once when it rises), the payload words a `fixed`
value or a `range`, `ready` inputs drawn at random, and per `burst` rule a counted stream: requests
on one channel carry a length, beats on another follow in request order with `last` set exactly on
beat length+1 of the oldest request (a beat is offered only when such a request is accepted or
being offered), as the request/beat ordering rules of a bus say. The assumption output is still
checked; a draw it rejects is drawn again (the held words keep their values). `--record 1:<out>,...`
records the outputs in every cycle.

`--stim <tsv>` replays a trace instead (a header row of input names, one row per cycle, as
`sym_verify`'s cex_inputs.tsv or abs_ic3.py's witness): every cycle is run whatever the assumption.

Writes <out>/sim.json ({"cycles", "violation": cycle or null, "asm_failed": cycle or null,
"records": {cond: [[values]...]}}) and <out>/stim.tsv (the inputs, one row per cycle, as
`sym_verify`'s cex_inputs.tsv).
"""
import json
import os
import shutil
import subprocess
import sys

VERILATOR = os.environ.get("VERILATOR", "verilator")


def master_code(M, widths, holds):
    """The C++ of a protocol-respecting master (see the module docstring), from its JSON:
    {"hold": [{"name": c, "valid": <in>, "ready": <out>, "payload": [<in>...]}],
     "ready": [<in>...], "fixed": {<in>: v}, "range": {<in>: [lo, hi]},
     "burst": [{"req": <hold name>, "len": <in>, "beat": <hold name>, "last": <in>, "depth": n}],
     "p_valid": 0.5, "p_ready": 0.7}
    Returns (declarations, per-draw lines, per-cycle update lines, the inputs it drives)."""
    pv, pr = float(M.get("p_valid", 0.5)), float(M.get("p_ready", 0.7))
    fixed, rng_ = M.get("fixed", {}), M.get("range", {})
    D, draw, driven = [], [], set()

    def word(n):
        w = widths[n]
        if n in holds:
            return f"{int(holds[n], 0)}ULL"
        if n in fixed:
            return f"{int(fixed[n])}ULL"
        if n in rng_:
            lo, hi = rng_[n]
            return f"({int(lo)}ULL + rng() % {int(hi) - int(lo) + 1}ULL)"
        return f"(rng() & {(1 << w) - 1 if w < 64 else 0xFFFFFFFFFFFFFFFF}ULL)"

    lastof = {b["beat"]: b for b in M.get("burst", [])}
    for c in M.get("hold", []):
        nm = c["name"]
        D.append(f"  bool h_{nm}_pend = false; unsigned long long h_{nm}_v = 0;")
        D += [f"  unsigned long long h_{nm}_{p} = 0;" for p in c["payload"]]
        driven |= {c["valid"]} | set(c["payload"])
    for b in M.get("burst", []):
        k = b["req"]
        D.append(f"  unsigned long long b_{k}_q[{int(b.get('depth', 16))}] = {{0}}; int b_{k}_rd = 0, b_{k}_cnt = 0;"
                 f" unsigned long long b_{k}_beat = 0;")
    for c in M.get("hold", []):
        nm = c["name"]
        draw.append(f"      if (h_{nm}_pend) {{")
        draw.append(f"        m->{c['valid']} = 1;")
        draw += [f"        m->{p} = h_{nm}_{p};" for p in c["payload"]]
        draw.append("      } else {")
        draw.append(f"        m->{c['valid']} = (rng() % 1000) < {int(pv * 1000)};")
        draw += [f"        m->{p} = {word(p)};" for p in c["payload"] if not (nm in lastof and p == lastof[nm]["last"])]
        draw.append("      }")
    for b in M.get("burst", []):
        req = next(c for c in M["hold"] if c["name"] == b["req"])
        beat = next(c for c in M["hold"] if c["name"] == b["beat"])
        k, D_ = b["req"], int(b.get("depth", 16))
        draw.append(f"      {{ long long hl = b_{k}_cnt ? (long long)b_{k}_q[b_{k}_rd] : (m->{req['valid']} ? (long long)m->{b['len']} : -1);")
        draw.append(f"        if (!h_{beat['name']}_pend) {{ if (hl < 0) m->{beat['valid']} = 0;"
                    f" else m->{b['last']} = ((long long)b_{k}_beat == hl); }} }}")
    for n in M.get("ready", []):
        draw.append(f"      m->{n} = (rng() % 1000) < {int(pr * 1000)};")
        driven.add(n)
    # after the accepted draw: handshakes, the held words, the burst queues (the monitor's update)
    U = []
    for c in M.get("hold", []):
        nm = c["name"]
        U.append(f"    {{ bool f = m->{c['valid']} && m->{c['ready']};")
        U.append(f"      h_{nm}_pend = m->{c['valid']} && !f;")
        U += [f"      h_{nm}_{p} = m->{p};" for p in c["payload"]]
        U.append(f"      h_{nm}_v = f; }}")
    for b in M.get("burst", []):
        req = next(c for c in M["hold"] if c["name"] == b["req"])
        k, D_ = b["req"], int(b.get("depth", 16))
        bf, rf = f"h_{b['beat']}_v", f"h_{b['req']}_v"
        U.append(f"    {{ bool from_req = b_{k}_cnt == 0; bool avail = !from_req || {rf};")
        U.append(f"      bool lastf = {bf} && avail && m->{b['last']};")
        U.append(f"      if ({rf} && !(lastf && from_req)) {{ b_{k}_q[(b_{k}_rd + b_{k}_cnt) % {D_}] = m->{b['len']}; b_{k}_cnt++; }}")
        U.append(f"      if (lastf && !from_req) {{ b_{k}_rd = (b_{k}_rd + 1) % {D_}; b_{k}_cnt--; }}")
        U.append(f"      if ({bf} && avail) b_{k}_beat = m->{b['last']} ? 0 : b_{k}_beat + 1; }}")
    return "\n".join(D), draw, "\n".join(U), driven


def main(argv):
    if len(argv) < 5:
        print(__doc__, file=sys.stderr)
        return 2
    top, io, out = argv[1], argv[2], argv[3]
    srcs, opts, i = [], {"--cycles": "200", "--seed": "1", "--tries": "64"}, 4
    records, holds, watch = [], {}, []
    while i < len(argv):
        a = argv[i]
        if a in ("--cycles", "--seed", "--tries", "--asm", "--prop", "--stim", "--master"):
            opts[a] = argv[i + 1]; i += 2
        elif a == "--hold":
            holds.update(dict(x.split("=") for x in argv[i + 1].split(","))); i += 2
        elif a == "--watch":
            watch += argv[i + 1].split(","); i += 2
        elif a == "--record":
            c, o = argv[i + 1].split(":")
            records.append((c, o.split(","))); i += 2
        elif a == "-F":
            srcs += ["-F", argv[i + 1]]; i += 2
        else:
            srcs.append(a); i += 1
    j = json.load(open(io))
    ins = [(p["name"], p["width"]) for p in sorted(j["inputs"], key=lambda p: p["ordinal"])]
    clk = next((n for n, _ in ins if n in ("clk_i", "clk", "clock")), None)
    os.makedirs(out, exist_ok=True)
    stim = opts.get("--stim")
    rows = []
    if stim:
        hdrs = None
        for l in open(stim):
            w_ = l.rstrip("\n").split("\t")
            if l.startswith("#") or not l.strip():
                continue
            if hdrs is None:
                hdrs = w_
                continue
            rows.append(dict(zip(hdrs, w_)))
        opts["--cycles"] = str(len(rows))
        opts["--tries"] = "1"
    master = json.load(open(opts["--master"])) if opts.get("--master") and not stim else None
    mdecl, mdraw, mupd, mdriven = master_code(master, dict(ins), holds) if master else ("", [], "", set())
    rnd = []
    for n, w in ins:
        if n == clk or n in mdriven:
            continue
        if n in holds:
            rnd.append(f"    m->{n} = {int(holds[n], 0)}ULL;")
        elif stim:
            rnd.append(f"    m->{n} = S_{n}[cyc];")
        elif w <= 64:
            mask = (1 << w) - 1
            rnd.append(f"    m->{n} = rng() & {mask}ULL;")
        else:
            rnd.append(f"    for (int k = 0; k < {(w + 31) // 32}; k++) m->{n}[k] = (uint32_t)rng();")
    row = " ".join(f'printf("\\t%llu", (unsigned long long)m->{n});' for n, w in ins if w <= 64)
    hdr = "\\t".join(n for n, w in ins if w <= 64)
    rec_code = []
    for k, (c, os_) in enumerate(records):
        vals = " ".join(f'fprintf(rf, "\\t%llu", (unsigned long long)m->{o});' for o in os_)
        cond = "1" if c == "1" else f"m->{c}"
        rec_code.append(f'    if ({cond}) {{ fprintf(rf, "{k}"); {vals} fprintf(rf, "\\n"); }}')
    stimdecl = ""
    if stim:
        for n, w in ins:
            if n != clk and n not in holds:
                vals = ",".join(str(int(r.get(n, "0"))) + "ULL" for r in rows) or "0ULL"
                stimdecl += f"  static const unsigned long long S_{n}[] = {{{vals}}};\n"
    wdecl = f"  long w0[{max(1, len(watch))}]; for (int k = 0; k < {max(1, len(watch))}; k++) w0[k] = -1;"
    wcode = "\n".join(f"    if (w0[{k}] < 0 && !m->{o}) w0[{k}] = cyc;" for k, o in enumerate(watch))
    wout = "\n".join(f'  fprintf(stderr, "WATCH {o} %ld\\n", w0[{k}]);' for k, o in enumerate(watch))
    asm = opts.get("--asm")
    prop = opts.get("--prop")
    cpp = f"""#include "V{top}.h"
#include "verilated.h"
#include <cstdio>
#include <random>
int main(int argc, char** argv) {{
  Verilated::commandArgs(argc, argv);
  V{top}* m = new V{top};
  std::mt19937_64 rng({int(opts['--seed'])});
  FILE* rf = fopen("{out}/records.tsv", "w");
  printf("cycle\\t{hdr}\\n");
  long viol = -1, asmf = -1, cyc = 0;
{stimdecl}
{wdecl}
{mdecl}
  {f'm->{clk} = 0;' if clk else ''}
  for (cyc = 0; cyc < {int(opts['--cycles'])}; cyc++) {{
    int t = 0;
    for (t = 0; t < {int(opts['--tries'])}; t++) {{
{chr(10).join(rnd)}
{chr(10).join(mdraw)}
      m->eval();
      {f'if (m->{asm}) break;' if asm else 'break;'}
    }}
    if (t == {int(opts['--tries'])} && {0 if stim else 1}) {{ asmf = cyc; break; }}
    printf("%ld", cyc); {row} printf("\\n");
{chr(10).join(rec_code)}
{wcode}
{mupd}
    {f'if (!m->{prop}) {{ viol = cyc; break; }}' if prop else ''}
    {f'm->{clk} = 1; m->eval(); m->{clk} = 0; m->eval();' if clk else 'm->eval();'}
  }}
  fclose(rf);
{wout}
  fprintf(stderr, "RESULT cycles=%ld violation=%ld asm_failed=%ld\\n", cyc, viol, asmf);
  delete m;
  return 0;
}}
"""
    od = os.path.join(out, "obj")
    shutil.rmtree(od, ignore_errors=True)
    open(os.path.join(out, "harness.cpp"), "w").write(cpp)
    cmd = [VERILATOR, "--cc", "--exe", "--build", "-j", "4", "-Wno-fatal", "-Wno-lint", "-Wno-style", "--no-assert",
           "--x-initial", "0", "--x-assign", "0", "--top-module", top, "-Mdir", od,
           os.path.join(out, "harness.cpp")] + srcs
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        open(os.path.join(out, "verilator.log"), "w").write(r.stdout + r.stderr)
        print(f"abs_sim: verilator failed (see {out}/verilator.log)")
        return 3
    with open(os.path.join(out, "stim.tsv"), "w") as f:
        r = subprocess.run([os.path.join(od, f"V{top}")], stdout=f, stderr=subprocess.PIPE, text=True)
    line = [l for l in r.stderr.splitlines() if l.startswith("RESULT")]
    kv = dict(x.split("=") for x in line[-1].split()[1:]) if line else {}
    recs = {}
    for l in open(os.path.join(out, "records.tsv")):
        w = l.split()
        if w:
            recs.setdefault(records[int(w[0])][0], []).append([int(x) for x in w[1:]])
    res = {"cycles": int(kv.get("cycles", 0)), "violation": None if kv.get("violation", "-1") == "-1" else int(kv["violation"]),
           "asm_failed": None if kv.get("asm_failed", "-1") == "-1" else int(kv["asm_failed"]),
           "records": {c: recs.get(c, []) for c, _ in records},
           "first_zero": {l.split()[1]: (None if l.split()[2] == "-1" else int(l.split()[2]))
                          for l in r.stderr.splitlines() if l.startswith("WATCH ")}}
    json.dump(res, open(os.path.join(out, "sim.json"), "w"))
    print(json.dumps({k: v for k, v in res.items() if k != "records"} |
                     {"recorded": {c: len(v) for c, v in res["records"].items()}} |
                     {"refuted": sorted(k for k, v in res["first_zero"].items() if v is not None)}))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
