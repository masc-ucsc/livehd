#!/usr/bin/env python3
"""abs_leaf.py -- the abstraction driver on one component of the family `buffers`, end to end.

  abs_leaf.py <top> <out dir> <source.sv>... [--cap-plus <n>]
                                                    (LHD=<lhd>, SYM_NAT=<native root>/nat; PATH with verilator)

`--cap-plus n` checks the point n entries coarser in capacity than the faithful one (a buffer whose
spec allows a push its RTL is not ready for: its push waits on a pop, the rank `blocked`).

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
3. the point's spec (`abs_dsl.py`; a bag of unchanged data in its slot form, `cert_spec`, one push
   and one pop channel per slot), its facts (`sym_refmap specfacts`), the product with the
   candidates, Houdini, and, when Houdini drops the refinement conjunct, the counterexample-driven
   repair (`abs_repair.py`: the dropped lines split, the guarded constants the cheap oracle mined
   that the counterexample violates added; Houdini again); the `.refmap` from the kept candidates
   with the ranks `abs_rank.py` chooses per channel (`zero`, then `blocked`); the trusted check
   (`sym_refmap refmap`);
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
import abs_rank  # noqa: E402
import abs_repair  # noqa: E402
import abs_search  # noqa: E402

NAT = os.environ.get("SYM_NAT", "")


def lhd_cert(top, srcs, out):
    LHD = os.environ["LHD"]
    w = os.path.join(out, "w")
    shutil.rmtree(w, ignore_errors=True)
    r1 = subprocess.run([LHD, "compile"] + srcs + ["--reader", "yosys-slang", "--top", top, "--set", "yosys.setundef=zero", "--set", "yosys.split_registers=false",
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


def product(top, io, srcs, d, specs, cands, invs, extra=()):
    os.makedirs(d, exist_ok=True)
    name = f"{top}_x3p"
    base = os.path.join(d, "base.sv")
    open(base, "w").write(base_top(name, top, io, list(extra) + ["// @PRODUCT@"]))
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


def slot_at(s, v, kind, which):
    """The index of the slot a push or a pop of stream `s` uses, on storage view `v`: the write
    pointer for a push; the read pointer (a FIFO) or the write pointer minus one (a stack) for a pop;
    a push in the cycle of a pop of a stack goes to the slot the pop frees."""
    P, pw = v["path"], max(1, v["pw"])
    wp = f"{P}.{v['wp']}" if v.get("wp") else f"{pw}'({P}.{v['cnt']})"
    rp = f"{P}.{v['rp']}" if v.get("rp") else f"{pw}'d0"
    if kind == "pop":
        return rp if which == 0 else f"{pw}'({wp} - {pw}'d1)"
    return wp if which == 0 else f"({abs_product_vbool(abs_channels.fires(s['out']))}) ? {pw}'({wp} - {pw}'d1) : {wp}"


def abs_product_vbool(f):
    import abs_product
    return abs_product.vbool(f)


def slot_candidates(s, v, cap):
    """Candidate equalities of a slot-form bag stream on view `v`: slot k is the storage's entry k,
    full when it is between the read pointer and the count (a circular buffer) or below the count
    (a stack), its fields the entry's when full and 0 otherwise."""
    P, f = v["path"], s["name"]
    pw, cw = max(1, v["pw"]), v["cw"]
    out = []
    for k in range(cap):
        if v.get("rp"):
            full = f"({cw}'({pw}'({pw}'d{k} - {P}.{v['rp']})) < {P}.{v['cnt']})"
        else:
            full = f"({cw}'d{k} < {P}.{v['cnt']})"
        out.append({"name": f"a_{f}_v_{k}_at_{abs_search.view_tag(v)}", "reg": f"{f}_v_{k}", "expr": full})
        for x, w in s["fields"]:
            ent = f"{P}.{v['arr']}[{k}]" if len(s["fields"]) == 1 else f"{P}.{v['arr']}[{k}].{x}"
            out.append({"name": f"a_{f}_{x}_{k}_at_{abs_search.view_tag(v)}", "reg": f"{f}_{x}_{k}",
                        "expr": f"{full} ? {ent} : {w}'d0"})
    return out


class Miner:
    """The cheap oracle's mined facts on a product (abs_repair.slice_probe on two random runs, then
    the constants and guarded constants), computed once, on first use."""

    def __init__(self, out, tag, pd, name, cert, files):
        self.args = (out, tag, pd, name, cert, files)
        self.done = False

    def get(self):
        if not self.done:
            out, tag, pd, name, cert, files = self.args
            io = cert.replace(".dcert", "_io.json")
            self.obs, self.samples = abs_repair.slice_probe(os.path.join(pd, "prod.sv"), name, io, files,
                                                            os.path.join(out, f"probe_{tag}"),
                                                            [["--seed", str(k), "--hold", "rst_ni=1", "--cycles", "2000"] for k in (1, 2)])
            self.guards = abs_repair.guards_of(self.obs)
            self.const, self.gconst = abs_repair.mine_consts(self.samples, [o[3] for o in self.obs], self.guards)
            Wd = abs_repair.reg_widths(abs_search.flops_of(io))
            self.vexpr = lambda n: abs_repair.vslice(n, Wd.__getitem__)
            self.done = True
        return self

    def consts(self, cti_file, tried):
        m = self.get()
        kc = abs_repair.op_consts(abs_repair.read_cti(cti_file), m.const, m.gconst, m.vexpr, m.guards, tried)
        tried.update(n for n, _ in kc)
        return kc


def repair(rec, out, tag, build, pd, pc, invs, H, cert, name, files, targets, miner=None):
    """The counterexample-driven repair (abs_repair.repair_loop) of a product's candidate lines:
    every flop slice recorded on two random runs (the cheap oracle), the guarded constants they
    show; per round, the dropped lines split and the constants the counterexample of each dropped
    target line violates added, the product rebuilt (`build(cands, invs, dir)`) and Houdini run again.
    Returns the last round's table and the candidate lists."""
    miner = miner or Miner(out, tag, pd, name, cert, files)
    done, tried, first = set(), set(), [True]

    def check(pool, r):
        if first[0]:
            first[0] = False
            return H, f"{pd}/work_h"
        d = os.path.join(out, f"repair_{tag}_r{r}")
        c_, n_, f_ = build(pool["cands"], pool["invs"], d)
        rr = run([f"{NAT}/sym_verify", c_, f"conj:{d}/cands.conj", "houdini", "asm:p_asm", "in:rst_ni=1", f"work:{d}/work_h"],
                 os.path.join(d, "houdini.log"))
        rec["steps"].append({"step": f"repair houdini {tag} r{r}", **rr})
        return abs_search.houdini_table(f"{d}/work_h"), f"{d}/work_h"

    def propose(pool, Ht, work, r):
        dropped = [(i["name"], i["expr"]) for i in pool["invs"] if Ht.get(i["name"], {}).get("verdict") == "dropped"]
        parts = abs_repair.op_split(dropped, done)
        new = {"invs": [{"name": n, "expr": e} for _, n, e in parts], "notes": {"split": sorted({p for p, _, _ in parts})}}
        new["notes"]["consts"] = []
        for t in targets:
            f = abs_repair.cti_file(work, t, Ht)
            if f:
                kc = miner.consts(f, tried)
                new["invs"] += [{"name": n, "expr": e} for n, e in kc]
                new["notes"]["consts"] += [n for n, _ in kc]
        return new

    pool = {"cands": list(pc), "invs": list(invs)}
    Hf, _, rounds = abs_repair.repair_loop(pool, check, propose, max_rounds=6, targets=targets)
    m = miner.get()
    rec.setdefault("repair", {})[tag] = {"slices": len(m.obs), "samples": len(m.samples), "constants": len(m.const),
                                         "guarded": len(m.gconst), "rounds": rounds}
    return Hf, pool["cands"], pool["invs"]


def final(rec, out, top, io, srcs, S, point, fam, sp, sdc, alpha, obs, kinv, extra, slotform, pop_first=False):
    """The observed top with the map, the invariant and every rank candidate; the ranks chosen per
    channel (abs_rank.search: `zero`, then `blocked` on the stream's other requirement); the
    trusted check of the `.refmap` with the chosen ranks."""
    fd = os.path.join(out, "final")
    os.makedirs(fd, exist_ok=True)
    obs = list(obs) + [(f"i_{i['name']}", 1, i["expr"]) for i in kinv] + [("rk0", 1, "1'b0")]
    st, cands = {}, {}
    for j, s in enumerate(S):
        f = s["name"]
        ci, co = s["in"], s["out"]
        obs += [(f"sl_push_{f}", 4, f"4'd{2 * j + 1}"), (f"sl_pop_{f}", 4, f"4'd{2 * j + 2}")]
        st[f] = {"push": (abs_channels.fires(ci), [f"in:{p}" for _, p, _ in ci["fields"]]),
                 "pop": (abs_channels.fires(co), [f"out:{p}" for _, p, _ in co["fields"]]),
                 "push_req": ("1", (f"in:{ci['valid']}" if not ci["validNeg"] else f"!out:{ci['valid']}")),
                 "pop_req": (("!out:" if co["validNeg"] else "out:") + co["valid"],
                             ("in:" + co["ready"]) if not co["readyNeg"] else f"!out:{co['ready']}"),
                 "push_at": f"at_push_{f}", "pop_at": f"at_pop_{f}", "pop_first": pop_first}
        # a push is ready when the in channel's ready holds; a pop when the out channel's valid does
        rdy_push = f"!{ci['ready']}" if ci["readyNeg"] else ci["ready"]
        rdy_pop = f"!{co['valid']}" if co["validNeg"] else co["valid"]
        own_push, own_pop = 2 * j + 1, 2 * j + 2
        chans = [(f"push_{f}", rdy_push, own_push, own_pop), (f"pop_{f}", rdy_pop, own_pop, own_push)]
        if s in slotform:
            chans = [(f"push_{f}_{k}", rdy_push, own_push, own_pop) for k in range(point[f"cap_{f}"])] + \
                    [(f"pop_{f}_{k}", rdy_pop, own_pop, own_push) for k in range(point[f"cap_{f}"])]
        for c, rdy, own, other in chans:
            cands[c] = [abs_rank.zero(f"4'd{own}"), abs_rank.blocked(rdy, f"4'd{own}", f"4'd{other}")]
            if s in slotform:
                # a slot channel waits until the pointer its events use reaches its slot
                kind, k = c.split("_")[0], int(c.rsplit("_", 1)[1])
                pw = max(1, (point[f"cap_{f}"] - 1).bit_length())
                cands[c].append(abs_rank.slot_dist(f"at_{kind}_{f}[{pw - 1}:0]", k, pw, f"4'd{own}"))
    for line in extra:
        nm = line.split("=")[0].split()[-1]
        obs.append((nm, 4, line.split("=", 1)[1].strip().rstrip(";")))
    obs += abs_rank.observers(cands)
    fname = f"{top}_x3"
    open(os.path.join(fd, "base.sv"), "w").write(base_top(fname, top, io, []))
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "sym_observe.py"), os.path.join(fd, "base.sv"), fname,
                    os.path.join(fd, "obs.sv")] + [f"{n}:{w}={e}" for n, w, e in obs], check=True, capture_output=True)
    lhd_cert(fname, srcs + [os.path.join(fd, "obs.sv")], fd)
    skel, regs = fam.cert_skeleton(point, st)
    L = [f"impl lean/{fname}.dcert", f"spec {os.path.relpath(sdc, fd)}"] + (["inv inv.txt"] if kinv else [])
    L += ["reset 0", "in rst_ni=1"] + [f"alpha {r} {alpha[r]}" for r in regs] + [f"init {r} 0" for r in regs] + skel
    if kinv:
        open(os.path.join(fd, "inv.txt"), "w").write("".join(f"{i['name']} i_{i['name']}\n" for i in kinv))

    def runf(f, tag):
        r = run([f"{NAT}/sym_refmap", "refmap", f, f"work:{fd}/work_{tag}"], os.path.join(fd, f"rank_{tag}.log"))
        return open(r["log"]).read()

    best, recs = abs_rank.search(L, cands, runf, fd, jobs=2)
    rec.setdefault("rank_search", []).append({"runs": recs, "chosen": best})
    none = sorted(c for c, k in best.items() if k is None)
    # the trusted check: every channel with a chosen rank ranked, the others checked for safety only
    open(os.path.join(fd, "map.refmap"), "w").write("\n".join(abs_rank.with_ranks(L, best, strip=True)) + "\n")
    r = run([f"{NAT}/sym_refmap", "refmap", os.path.join(fd, "map.refmap"), f"work:{fd}/work"], os.path.join(fd, "refmap.log"))
    r.update(abs_search.refmap_stats(f"{fd}/work"))
    rec["steps"].append({"step": "refmap", **r})
    rec["verdict"] = r["result"]
    rec["unranked"] = none
    if none:
        # the counterexamples of the failed rank obligations (every candidate's run): the progress
        # repair adds the facts they violate
        return [os.path.join(fd, f"work_k{k}", x) for k in range(len(recs)) if os.path.isdir(os.path.join(fd, f"work_k{k}"))
                for x in sorted(os.listdir(os.path.join(fd, f"work_k{k}")))
                if x.startswith("cti_rank") and x.split("_", 2)[-1][:-4] in set(none)]


def main(argv):
    cap_plus = 0
    if "--cap-plus" in argv:
        i = argv.index("--cap-plus")
        cap_plus = int(argv[i + 1])
        argv = argv[:i] + argv[i + 2:]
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
    targets = [f"ok{pre}" for pre, _, _ in specs]
    if any(H.get(t, {}).get("verdict") != "kept" for t in targets):
        # the counterexample-driven repair of the interface constraints' invariant: a constraint that
        # is sound but not inductive with the storage templates alone gets the facts it needs; a
        # refuted one keeps failing and goes to the bounded search below
        build = lambda c_, i_, d: product(top, io, srcs, d, specs, c_, i_)
        H, cands, invs = repair(rec, out, "constraints", build, cd, cands, invs, H, cert, name, files, targets)
        invs = [i for i in invs if H.get(i["name"], {}).get("verdict") == "kept"]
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
        point.update({f"order_{f}": order, f"data_{f}": data, f"cap_{f}": (min(caps) if caps else 2 * s["cap"]) + cap_plus})
    rec["lattice"], rec["point"] = lattice, point
    # 3. the point: spec, facts, product with candidates, Houdini, refmap
    fam = abs_dsl.FAMILIES["buffers"]({"streams": [{"name": s["name"], "fields": s["fields"]} for s in S]})
    sd = os.path.join(out, "spec")
    os.makedirs(sd, exist_ok=True)
    sp = fam.cert_spec(f"abs_{top}_spec", point)
    open(os.path.join(sd, f"{sp.name}.sv"), "w").write(sp.verilog())
    sdc = lhd_cert(sp.name, [os.path.join(sd, f"{sp.name}.sv")], sd)
    open(os.path.join(sd, "spec.specfacts"), "w").write(sp.specfacts(os.path.relpath(sdc, sd)))
    rec["steps"].append({"step": "specfacts", **run([f"{NAT}/sym_refmap", "specfacts", os.path.join(sd, "spec.specfacts"),
                                                     f"work:{sd}/work"], os.path.join(sd, "specfacts.log"))})
    slotform = [x for x in S if point[f"order_{x['name']}"] == "bag" and point[f"data_{x['name']}"] == "unchanged"]
    pd = os.path.join(out, "prod")
    choices = [(0, 0), (0, 1), (1, 1)] if slotform else [(0, 0)]
    for ci_, (wpush, wpop) in enumerate(choices):
        slots, pc, extra = [], [], []
        for s in S:
            f = s["name"]
            if s in slotform:
                v = next(v for v in views if v["kind"] == "circ" and v["ew"] == sum(w for _, w in s["fields"]))
                pw = max(1, v["pw"])
                extra += [f"  wire [{pw - 1}:0] at_push_{f} = {slot_at(s, v, 'push', wpush)};",
                          f"  wire [{pw - 1}:0] at_pop_{f} = {slot_at(s, v, 'pop', wpop)};"]
                ci, co = s["in"], s["out"]
                pu = [{"chan": f"push_{f}_{k}", "fire": f"({abs_channels.fires(ci)})&out:at_push_{f}=={k}",
                       "resp": [f"in:{p}" for _, p, _ in ci["fields"]]} for k in range(point[f"cap_{f}"])]
                po = [{"chan": f"pop_{f}_{k}", "fire": f"({abs_channels.fires(co)})&out:at_pop_{f}=={k}",
                       "obs": [f"out:{p}" for _, p, _ in co["fields"]]} for k in range(point[f"cap_{f}"])]
                slots += (po + pu) if wpush == 1 else (pu + po)
                pc += slot_candidates(s, v, point[f"cap_{f}"])
                continue
            sl = slots_of(s, point[f"data_{f}"])
            slots += sl
            if point[f"data_{f}"] == "unchanged":
                pc += abs_search.buffer_candidates(f, s["fields"], point[f"cap_{f}"], views)
            else:
                pc += [{"name": f"cnt_{f}_{i}", "reg": f"{f}_cnt", "expr": abs_search.view_count(v)}
                       for i, v in enumerate(views) if v["kind"] in ("circ", "spill") and v["ew"] == sum(w for _, w in s["fields"])]
        cert, name, files = product(top, io, srcs, pd, [("", sp, slots)], [dict(c, spec="") for c in pc], invs, extra)
        r = run([f"{NAT}/sym_verify", cert, f"conj:{pd}/cands.conj", "houdini", "asm:p_asm", "in:rst_ni=1", f"work:{pd}/work_h"],
                os.path.join(pd, "houdini.log"))
        rec["steps"].append({"step": "map houdini" + (f" (slot indices {wpush},{wpop})" if slotform else ""), **r})
        H = abs_search.houdini_table(f"{pd}/work_h")
        if H.get("ok", {}).get("verdict") == "kept" or ci_ == len(choices) - 1:
            break
    build = lambda c_, i_, d: product(top, io, srcs, d, [("", sp, slots)], [dict(c, spec="") for c in c_], i_, extra)
    miner = Miner(out, "map", pd, name, cert, files)
    if H.get("ok", {}).get("verdict") != "kept" and not slotform:
        H, pc, invs = repair(rec, out, "map", build, pd, pc, invs, H, cert, name, files, ["ok"], miner)
    tried = set()
    for it in range(4):
        if H.get("ok", {}).get("verdict") != "kept":
            rec["verdict"] = "no map (the refinement conjunct was dropped)"
            break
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
            break
        ctis = final(rec, out, top, io, srcs, S, point, fam, sp, sdc, alpha, obs, kinv, extra, slotform, wpush == 1)
        if not ctis:
            break
        # the progress repair: a rank obligation's counterexample is a state the invariant allows
        # where the channel is stuck; the mined facts it violates strengthen the invariant
        props = [p for f in ctis for p in miner.consts(f, tried)]
        rec.setdefault("progress_repair", []).append({"ctis": [os.path.basename(f) for f in ctis], "added": [n for n, _ in props]})
        if not props:
            break
        invs = invs + [{"name": n, "expr": e} for n, e in props]
        d = os.path.join(out, f"prog_r{it + 1}")
        cert2, _, _ = build(pc, invs, d)
        rr = run([f"{NAT}/sym_verify", cert2, f"conj:{d}/cands.conj", "houdini", "asm:p_asm", "in:rst_ni=1", f"work:{d}/work_h"],
                 os.path.join(d, "houdini.log"))
        rec["steps"].append({"step": f"progress repair houdini r{it + 1}", **rr})
        H = abs_search.houdini_table(f"{d}/work_h")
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
