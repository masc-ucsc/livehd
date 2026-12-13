#!/usr/bin/env python3
"""abs_leaf.py -- the abstraction driver on one component of the family `buffers`, end to end.

  abs_leaf.py <top> <out dir> <source.sv>...        (LHD=<lhd>, SYM_NAT=<native root>/nat; PATH with verilator)

From the RTL alone:
1. the component's certificate (lhd) and its channels (`abs_channels.py`); its streams (an in and an
   out channel with the same fields); the storage structures of its flops (`abs_search.py`) and the
   capacity they suggest per stream;
2. the faithful search, Houdini over interface constraints: one product (`abs_product.py`) with one
   spec chain per constraint and stream (`ord`: order fifo, data unchanged; `bag`: any order, data
   unchanged; `cap<N>`: at most N entries, for the mined N and N-1) and every candidate equality;
   `sym_verify conj: houdini` keeps the sound ones; each dropped constraint goes to the bounded
   search from the start (`sym_verify ... base`): refuted with a real trace, or unknown. The
   faithful point per stream is the conjunction of the kept constraints (order fifo if `ord` is
   kept, else bag if `bag` is, else none; data unchanged if either is; the least kept capacity);
3. the point's spec (`abs_dsl.py`), its facts (`sym_refmap specfacts`), the product with the
   candidates, Houdini, and the `.refmap` from the kept candidates; the trusted check
   (`sym_refmap refmap`, every channel ranked 0);
4. the cheap oracle on the final product (`abs_sim.py`, random inputs) and IC3 seeded with the kept
   candidates (`abs_ic3.py --seeded`), both untrusted, recorded.
Writes <out>/leaf.json and <out>/lattice.tsv (constraint, verdict, how, witness).
"""
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import abs_channels  # noqa: E402
import abs_dsl  # noqa: E402
import abs_search  # noqa: E402

NAT = os.environ.get("SYM_NAT", "")


def lhd_cert(top, srcs, out):
    LHD = os.environ["LHD"]
    w = os.path.join(out, "w")
    shutil.rmtree(w, ignore_errors=True)
    r1 = subprocess.run([LHD, "compile"] + srcs + ["--reader", "yosys-slang", "--top", top, "--set", "yosys.setundef=zero",
                         "--emit-dir", f"lg:{w}/lg", "--workdir", f"{w}/wc"], capture_output=True, text=True)
    r2 = subprocess.run([LHD, "compile", f"lg:{w}/lg", "--top", top, "--workdir", f"{w}/we", "--emit-dir", f"lean:{out}/lean",
                         "--set", "compile.flatten=true", "--set", "formal.lean.mode=verified_compiler",
                         "--set", "formal.lean.max_width=0"], capture_output=True, text=True)
    if r1.returncode or r2.returncode:
        raise SystemExit(f"lhd failed on {top} in {out}:\n{r1.stdout[-1500:]}{r2.stdout[-1500:]}")
    return os.path.join(out, "lean", f"{top}.dcert")


def run(cmd, log):
    rec, _ = abs_search.run(cmd, log)
    return rec


def base_top(name, top, io, body):
    j = json.load(open(io))
    ports = [("input", p["name"], p["width"]) for p in sorted(j["inputs"], key=lambda p: p["ordinal"])]
    ports += [("output", p["name"], p["width"]) for p in sorted(j["outputs"], key=lambda p: p["ordinal"])]
    L = [f"module {name} ("]
    L.append(",\n".join(f"  {d} {'' if w == 1 else f'[{w - 1}:0] '}{n}" for d, n, w in ports))
    L.append(");")
    L.append(f"  {top} i_top (" + ", ".join(f".{n}({n})" for _, n, _ in ports) + ");")
    L += body
    L.append("endmodule")
    return "\n".join(L) + "\n"


def slots_of(s, data):
    ci, co = s["in"], s["out"]
    push = {"chan": f"push_{s['name']}", "fire": abs_channels.fires(ci)}
    pop = {"chan": f"pop_{s['name']}", "fire": abs_channels.fires(co)}
    if data == "unchanged":
        push["resp"] = [f"in:{p}" for _, p, _ in ci["fields"]]
        pop["obs"] = [f"out:{p}" for _, p, _ in co["fields"]]
    return [push, pop]


def pick_expr(s, cap):
    """A bag pop's pick: the first stored entry equal to the popped fields (state before the slot)."""
    co = s["out"]
    eq = lambda k: " && ".join(f"{{st}}{s['name']}_{f}_{k} == {p}" for f, p, _ in co["fields"])
    e = "4'd0"
    for k in reversed(range(cap)):
        e = f"({eq(k)}) ? 4'd{k} : {e}"
    return "expr:" + e


def product(top, io, srcs, d, specs, cands, invs):
    os.makedirs(d, exist_ok=True)
    name = f"{top}_x3p"
    base = os.path.join(d, "base.sv")
    open(base, "w").write(base_top(name, top, io, ["// @PRODUCT@"]))
    sp_list = []
    for pre, sp, slots in specs:
        step = os.path.join(d, f"{sp.name}_step.sv")
        open(step, "w").write(sp.step_verilog())
        sp_list.append({"prefix": pre, "spec": sp.product_spec(step), "slots": slots})
    P = {"specs": sp_list, "clk": "clk_i", "asm": "1'b1", "candidates": cands, "invariants": invs}
    json.dump(P, open(os.path.join(d, "product.json"), "w"), indent=1)
    r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_product.py"), os.path.join(d, "product.json"), base,
                        name, d], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"abs_product failed: {r.stdout}{r.stderr}")
    files = os.path.join(d, "files.f")
    open(files, "w").write("\n".join(srcs + [os.path.join(d, "prod.sv")]) + "\n")
    return lhd_cert(name, srcs + [os.path.join(d, "prod.sv")], d), name, files


def main(argv):
    top, out, srcs = argv[1], os.path.abspath(argv[2]), [os.path.abspath(x) for x in argv[3:]]
    os.makedirs(out, exist_ok=True)
    rec = {"top": top, "steps": []}
    dc = lhd_cert(top, srcs, os.path.join(out, "dut"))
    io = dc.replace(".dcert", "_io.json")
    ports, _ = abs_channels.load_ports(io)
    chans, _ = abs_channels.infer(ports)
    views = abs_search.structures(abs_search.flops_of(io), "i_top.")
    S = []
    for ci, co in abs_search.pair_streams(chans):
        fields = [(f, w) for f, _, w in ci["fields"]]
        caps = [v["depth"] for v in views if v["kind"] in ("circ", "spill") and v["ew"] == sum(w for _, w in fields)]
        S.append({"name": abs_search.stream_name(ci, co), "in": ci, "out": co, "fields": fields, "cap": max(caps or [1])})
    rec["streams"] = [{"name": s["name"], "in": s["in"]["name"], "out": s["out"]["name"], "cap_mined": s["cap"]} for s in S]
    invs = []
    for v in views:
        invs += [{"name": n, "expr": e} for n, e in abs_search.view_invariants(v)]
    # 2. Houdini over interface constraints
    specs, cands = [], []
    for s in S:
        f = s["name"]
        fam1 = abs_dsl.FAMILIES["buffers"]({"streams": [{"name": f, "fields": s["fields"]}]})
        tests = [("_ord_" + f, {f"order_{f}": "fifo", f"data_{f}": "unchanged", f"cap_{f}": 2 * s["cap"]}),
                 ("_bag_" + f, {f"order_{f}": "bag", f"data_{f}": "unchanged", f"cap_{f}": 2 * s["cap"]})]
        tests += [(f"_cap{N}_{f}", {f"order_{f}": "fifo", f"data_{f}": "free", f"cap_{f}": N}) for N in (s["cap"], s["cap"] - 1) if N >= 1]
        for pre, pt in tests:
            sp = fam1.spec(f"abs{pre}", pt)
            sl = slots_of(s, pt[f"data_{f}"])
            if pt[f"order_{f}"] == "bag":
                sl[1]["resp"] = [pick_expr(s, pt[f"cap_{f}"])]
            specs.append((pre, sp, sl))
            if pt[f"data_{f}"] == "unchanged":
                cands += [dict(c, name=c["name"] + pre, spec=pre) for c in abs_search.buffer_candidates(f, s["fields"], pt[f"cap_{f}"], views)]
            else:
                cands += [{"name": f"cnt{pre}_{i}", "reg": f"{f}_cnt", "expr": abs_search.view_count(v), "spec": pre}
                          for i, v in enumerate(views) if v["kind"] in ("circ", "spill") and v["ew"] == sum(w for _, w in s["fields"])]
    cd = os.path.join(out, "constraints")
    cert, name, files = product(top, io, srcs, cd, specs, cands, invs)
    r = run([f"{NAT}/sym_verify", cert, f"conj:{cd}/cands.conj", "houdini", "asm:p_asm", "in:rst_ni=1", f"work:{cd}/work_h"],
            os.path.join(cd, "houdini.log"))
    rec["steps"].append({"step": "constraint houdini", **r})
    H = abs_search.houdini_table(f"{cd}/work_h")
    lattice, point = [], {}
    for pre, sp, _ in specs:
        kept = H.get(f"ok{pre}", {}).get("verdict") == "kept"
        row = {"constraint": pre.lstrip("_"), "verdict": "sound" if kept else "?", "how": "Houdini (kept)" if kept else ""}
        if not kept:
            rb = run([f"{NAT}/sym_verify", cert, f"p_ok{pre}", "asm:p_asm", "in:rst_ni=1", "base", "k:2,4,6,8",
                      f"work:{cd}/work_b{pre}"], os.path.join(cd, f"bmc{pre}.log"))
            wit = sorted(x for x in os.listdir(f"{cd}/work_b{pre}") if x.endswith("cex_inputs.tsv")) if os.path.isdir(f"{cd}/work_b{pre}") else []
            row.update({"verdict": "refuted" if wit else "unknown", "how": f"bounded search: {rb['result'][:60]}",
                        "witness": os.path.join(f"{cd}/work_b{pre}", wit[0]) if wit else ""})
        lattice.append(row)
    for s in S:
        f = s["name"]
        ok = {r["constraint"]: r["verdict"] == "sound" for r in lattice}
        order = "fifo" if ok.get(f"ord_{f}") else "bag"
        data = "unchanged" if (ok.get(f"ord_{f}") or ok.get(f"bag_{f}")) else "free"
        caps = [N for N in (s["cap"] - 1, s["cap"]) if ok.get(f"cap{N}_{f}")]
        point.update({f"order_{f}": order, f"data_{f}": data, f"cap_{f}": min(caps) if caps else 2 * s["cap"]})
    rec["lattice"], rec["point"] = lattice, point
    # 3. the point: spec, facts, product with candidates, Houdini, refmap
    fam = abs_dsl.FAMILIES["buffers"]({"streams": [{"name": s["name"], "fields": s["fields"]} for s in S]})
    sd = os.path.join(out, "spec")
    os.makedirs(sd, exist_ok=True)
    sp = fam.spec(f"abs_{top}_spec", point)
    open(os.path.join(sd, f"{sp.name}.sv"), "w").write(sp.verilog())
    sdc = lhd_cert(sp.name, [os.path.join(sd, f"{sp.name}.sv")], sd)
    open(os.path.join(sd, "spec.specfacts"), "w").write(sp.specfacts(os.path.relpath(sdc, sd)))
    rec["steps"].append({"step": "specfacts", **run([f"{NAT}/sym_refmap", "specfacts", os.path.join(sd, "spec.specfacts"),
                                                     f"work:{sd}/work"], os.path.join(sd, "specfacts.log"))})
    slots, pc = [], []
    for s in S:
        f = s["name"]
        sl = slots_of(s, point[f"data_{f}"])
        if point[f"order_{f}"] == "bag" and point[f"data_{f}"] == "unchanged":
            sl[1]["resp"] = [pick_expr(s, point[f"cap_{f}"])]
        slots += sl
        if point[f"data_{f}"] == "unchanged":
            pc += abs_search.buffer_candidates(f, s["fields"], point[f"cap_{f}"], views)
        else:
            pc += [{"name": f"cnt_{f}_{i}", "reg": f"{f}_cnt", "expr": abs_search.view_count(v)}
                   for i, v in enumerate(views) if v["kind"] in ("circ", "spill") and v["ew"] == sum(w for _, w in s["fields"])]
    pd = os.path.join(out, "prod")
    cert, name, files = product(top, io, srcs, pd, [("", sp, slots)], [dict(c, spec="") for c in pc], invs)
    r = run([f"{NAT}/sym_verify", cert, f"conj:{pd}/cands.conj", "houdini", "asm:p_asm", "in:rst_ni=1", f"work:{pd}/work_h"],
            os.path.join(pd, "houdini.log"))
    rec["steps"].append({"step": "map houdini", **r})
    H = abs_search.houdini_table(f"{pd}/work_h")
    if H.get("ok", {}).get("verdict") != "kept":
        rec["verdict"] = "no map (the refinement conjunct was dropped)"
    else:
        kept = [c for c in pc if H.get(c["name"], {}).get("verdict") == "kept"]
        kinv = [i for i in invs if H.get(i["name"], {}).get("verdict") == "kept"]
        alpha, obs = {}, []
        W = dict(sp.regs)
        for c in kept:
            if c["reg"] not in alpha:
                alpha[c["reg"]] = f"a_{c['reg']}"
                obs.append((f"a_{c['reg']}", W[c["reg"]], f"{W[c['reg']]}'({c['expr']})"))
        missing = [r for r in W if r not in alpha]
        if missing:
            rec["verdict"] = f"no candidate kept for {missing}"
        else:
            fd = os.path.join(out, "final")
            os.makedirs(fd, exist_ok=True)
            obs += [(f"i_{i['name']}", 1, i["expr"]) for i in kinv] + [("rk0", 1, "1'b0")]
            for j, s in enumerate(S):
                obs += [(f"sl_push_{s['name']}", 4, f"4'd{2 * j + 1}"), (f"sl_pop_{s['name']}", 4, f"4'd{2 * j + 2}")]
            fname = f"{top}_x3"
            open(os.path.join(fd, "base.sv"), "w").write(base_top(fname, top, io, []))
            subprocess.run([sys.executable, "-I", os.path.join(HERE, "sym_observe.py"), os.path.join(fd, "base.sv"), fname,
                            os.path.join(fd, "obs.sv")] + [f"{n}:{w}={e}" for n, w, e in obs], check=True, capture_output=True)
            fdc = lhd_cert(fname, srcs + [os.path.join(fd, "obs.sv")], fd)
            st = {}
            for s in S:
                ci, co = s["in"], s["out"]
                st[s["name"]] = {"push": (abs_channels.fires(ci), [f"in:{p}" for _, p, _ in ci["fields"]]),
                                 "pop": (abs_channels.fires(co), [f"out:{p}" for _, p, _ in co["fields"]]),
                                 "push_req": ("1", (f"in:{ci['valid']}" if not ci["validNeg"] else f"!out:{ci['valid']}")),
                                 "pop_req": (("!out:" if co["validNeg"] else "out:") + co["valid"],
                                             ("in:" + co["ready"]) if not co["readyNeg"] else f"!out:{co['ready']}")}
            skel, regs = fam.refmap_skeleton(point, st)
            if any(point[f"order_{s['name']}"] == "bag" for s in S):
                # a bag's pop takes its pick as a response word: the same first-match expression, as an observer
                for s in S:
                    if point[f"order_{s['name']}"] == "bag":
                        skel = [l if not l.startswith(f"slot pop_{s['name']} ") else l + f" resp:out:pk_{s['name']}" for l in skel]
            L = [f"impl lean/{fname}.dcert", f"spec {os.path.relpath(sdc, fd)}"] + (["inv inv.txt"] if kinv else [])
            L += ["reset 0", "in rst_ni=1"] + [f"alpha {r} {alpha[r]}" for r in regs] + [f"init {r} 0" for r in regs] + skel
            open(os.path.join(fd, "map.refmap"), "w").write("\n".join(L) + "\n")
            if kinv:
                open(os.path.join(fd, "inv.txt"), "w").write("".join(f"{i['name']} i_{i['name']}\n" for i in kinv))
            r = run([f"{NAT}/sym_refmap", "refmap", os.path.join(fd, "map.refmap"), f"work:{fd}/work"], os.path.join(fd, "refmap.log"))
            r.update(abs_search.refmap_stats(f"{fd}/work"))
            rec["steps"].append({"step": "refmap", **r})
            rec["verdict"] = r["result"]
    # 4. the untrusted oracles on the final product
    s1 = subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_sim.py"), name, cert.replace(".dcert", "_io.json"),
                         os.path.join(pd, "sim"), "-F", files, "--cycles", "2000", "--hold", "rst_ni=1", "--asm", "p_asm",
                         "--prop", "p_ok"], capture_output=True, text=True)
    rec["simulation"] = (s1.stdout.strip().splitlines() or [""])[-1]
    props = ["p_ok"] + [f"c_{c['name']}" for c in pc] + [f"i_{i['name']}" for i in invs]
    s2 = subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_ic3.py"), name, cert.replace(".dcert", "_io.json"),
                         os.path.join(pd, "ic3"), "-F", files, "--props", ",".join(props), "--asm", "p_asm", "--hold", "rst_ni=1",
                         "--seeded", "--time-limit", "120"], capture_output=True, text=True)
    rec["ic3_seeded"] = (s2.stdout.strip().splitlines() or [""])[-1]
    json.dump(rec, open(os.path.join(out, "leaf.json"), "w"), indent=1)
    with open(os.path.join(out, "lattice.tsv"), "w") as f:
        f.write("constraint\tverdict\thow\twitness\n")
        for r in lattice:
            f.write(f"{r['constraint']}\t{r['verdict']}\t{r['how']}\t{r.get('witness', '')}\n")
    print(json.dumps({"point": point, "verdict": rec.get("verdict", "")[:40], "lattice": {r["constraint"]: r["verdict"] for r in lattice}}))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
