#!/usr/bin/env python3
"""abs_cegar.py -- component-level CEGAR for adequacy, on a chain of buffer components.

  abs_cegar.py <task.json> <out dir>      (LHD=<lhd>, SYM_NAT=<native root>/nat)

The system is a chain of components c_0 .. c_{K-1}, each abstracted by a point of the family
`buffers` (one stream; axes order, data, capacity), wired c_i's pop to c_{i+1}'s push. The goal G is
a point of the same family over the chain's outer events (c_0's push, c_{K-1}'s pop). The task names
each component's faithful point (its least sound point: from its lattice table, the driver's
faithful search on the RTL); every point at least as coarse is sound (the order lemmas of
`HDLProof.Abstraction.Templates`: `cap_mono`, `bag_of_fifo`, and free data allowing more).

The abstract system is a design (Verilog, built by lhd): each cycle one event, chosen by an input
`ev`, steps the components it names (a wire steps both ends; the consumer takes the producer's
presented fields, or a free word when the producer's data is free); the assumption `p_asm` says
the event is allowed by its components. The goal is checked by `abs_product.py`'s product: G's step
chain over the outer events, its conjunct `p_ok`.

The loop, from the coarse end (every component at bag, free data, the task's largest capacity):
1. check G on the abstract system: rIC3 (`abs_ic3.py`, IC3 on `p_ok` under `p_asm`);
2. on a counterexample (an abstract trace), try each component's one-step refinements that stay
   sound (at least as coarse as its faithful point), in a fixed order (data, order, capacity, by
   component): replay the trace on the refined system (`abs_sim.py --stim`); the first refinement
   under which the trace is no longer possible (an event not allowed, or `p_ok` holding) is taken,
   and the trace is recorded as the step's counterexample. No sound refinement excludes it: G is not
   provable from these components' abstractions in L (stop).
3. once G holds, coarsen: each one-step coarsening of each component is tried, and kept when G still
   holds; each rejected one is recorded with its counterexample (the vector is then locally
   maximal: no single further coarsening keeps G).
4. the final vector's trusted check: `sym_verify conj: houdini` on the product with the candidate
   equalities "G's queue = the components' queues, the later component's entries first" (the
   kept set with `p_ok` is an inductive invariant: on every run from the start, G accepts the
   system's outer events).
Writes <out>/cegar.json (every step) and <out>/adequacy.tsv.
"""
import copy
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import abs_dsl  # noqa: E402
import abs_search  # noqa: E402

AXES = ("data", "order", "cap")


def pt(order, data, cap):
    return {"order_f": order, "data_f": data, "cap_f": cap}


def finer(p, axis):
    q = dict(p)
    if axis == "data":
        if p["data_f"] == "free":
            q["data_f"] = "unchanged"
            return q
    elif axis == "order":
        if p["order_f"] == "bag":
            q["order_f"] = "fifo"
            return q
    elif axis == "cap":
        if p["cap_f"] > 1:
            q["cap_f"] = p["cap_f"] - 1
            return q
    return None


def coarser(p, axis, capmax):
    q = dict(p)
    if axis == "data" and p["data_f"] == "unchanged":
        q["data_f"] = "free"
        return q
    if axis == "order" and p["order_f"] == "fifo":
        q["order_f"] = "bag"
        return q
    if axis == "cap" and p["cap_f"] < capmax:
        q["cap_f"] = p["cap_f"] + 1
        return q
    return None


def le(p, q):
    """p at least as precise as q."""
    return ((p["order_f"] == "fifo" or q["order_f"] == "bag") and (p["data_f"] == "unchanged" or q["data_f"] == "free")
            and p["cap_f"] <= q["cap_f"])


def system(task, vec, d):
    """The abstract system and the product with G; returns (dcert, io, top, files.f)."""
    os.makedirs(d, exist_ok=True)
    F = [tuple(x) for x in task["fields"]]
    W = sum(w for _, w in F)
    K = len(vec)
    fam = lambda: abs_dsl.FAMILIES["buffers"]({"streams": [{"name": "f", "fields": F}]})
    mods, L = [], []
    EW = max(1, (K + 1).bit_length())
    ins = ["  input clk_i", "  input rst_ni", f"  input [{EW - 1}:0] ev", f"  input [{W - 1}:0] d_in"]
    for i in range(K):
        ins += [f"  input [{W - 1}:0] d_free{i}", f"  input [3:0] pick{i}"]
    L.append("module abs_sys (")
    L.append(",\n".join(ins))
    L.append(");")
    asm = []
    for i, p in enumerate(vec):
        sp = fam().spec(f"cg_c{i}", p)
        mods.append(sp.step_verilog())
        regs = sp.regs
        for n, w in regs:
            L.append(f"  reg [{w - 1}:0] c{i}_{n};")
            L.append(f"  wire [{w - 1}:0] c{i}_nx_{n};")
        outs = [(n, w) for n, w, _ in sp.outs]
        for n, w in outs:
            L.append(f"  wire [{w - 1}:0] c{i}_{n};")
        # this component's event: 0 none, 1 push, 2 pop
        push = f"(ev == {EW}'d{i})"
        pop = f"(ev == {EW}'d{i + 1})"
        L.append(f"  wire [1:0] c{i}_sel = {push} ? 2'd0 : ({pop} ? 2'd1 : 2'd3);")
        src = "d_in" if i == 0 else (f"c{i - 1}_pres")
        conns = [".sel(c{0}_sel)".format(i)]
        for n, w in sp.inputs:
            if n == "sel":
                continue
            if n == "f_pick":
                conns.append(f".f_pick(pick{i}[{w - 1}:0])")
            else:
                fld = n[2:]
                lo = sum(ww for ff, ww in F[:[x for x, _ in F].index(fld)])
                conns.append(f".{n}({src}[{lo + dict(F)[fld] - 1}:{lo}])")
        conns += [f".{n}(c{i}_{n})" for n, _ in regs] + [f".nx_{n}(c{i}_nx_{n})" for n, _ in regs]
        conns += [f".{n}(c{i}_{n})" for n, _ in outs]
        L.append(f"  cg_c{i}_step u_c{i} ({', '.join(conns)});")
        L.append("  always @(posedge clk_i) begin")
        for n, _ in regs:
            L.append(f"    c{i}_{n} <= c{i}_nx_{n};")
        L.append("  end")
        # what the component presents on its pop: the stored fields, or a free word
        if p["data_f"] == "unchanged":
            L.append(f"  wire [{W - 1}:0] c{i}_pres = {{{', '.join(f'c{i}_f_{f}_o' for f, _ in reversed(F))}}};")
        else:
            L.append(f"  wire [{W - 1}:0] c{i}_pres = d_free{i};")
        asm.append(f"(!{push} || c{i}_ok_push_f)")
        asm.append(f"(!{pop} || c{i}_ok_pop_f)")
    L.append(f"  wire ev_ok = (ev <= {EW}'d{K}) && " + " && ".join(asm) + ";")
    L.append("// @PRODUCT@")
    L.append("endmodule")
    base = os.path.join(d, "base.sv")
    open(base, "w").write("\n".join(L) + "\n" + "\n".join(mods))
    g = fam().spec("cg_goal", task["goal"])
    gstep = os.path.join(d, "cg_goal_step.sv")
    open(gstep, "w").write(g.step_verilog())
    gd = task["goal"]["data_f"] == "unchanged"
    push = {"chan": "push_f", "fire": "in:ev==0"}
    pop = {"chan": "pop_f", "fire": f"in:ev=={K}"}
    if gd:
        push["resp"] = ["in:d_in"]
        pop["obs"] = [f"out:c{K - 1}_pres"]
        if task["goal"]["order_f"] == "bag":
            e = "4'd0"
            for k in reversed(range(task["goal"]["cap_f"])):
                e = f"({{st}}f_{F[0][0]}_{k} == c{K - 1}_pres) ? 4'd{k} : {e}"
            pop["resp"] = ["expr:" + e]
    slots = [push, pop]
    # G's candidate equalities: its queue is the components' queues, the later component's first
    cands = []
    cnts = [f"c{i}_f_cnt" for i in range(K)]
    tot = " + ".join(f"6'({c})" for c in cnts)
    cands.append({"name": "g_cnt", "reg": "f_cnt", "expr": tot})
    if task["goal"]["data_f"] == "unchanged" and all(p["data_f"] == "unchanged" for p in vec):
        for k in range(task["goal"]["cap_f"]):
            for f, w in F:
                # entry k of the concatenation c_{K-1}, ..., c_0
                e = f"{w}'d0"
                for i in range(K):
                    off = " + ".join(f"6'(c{j}_f_cnt)" for j in range(i + 1, K)) or "6'd0"
                    terms = []
                    for m in range(vec[i]["cap_f"]):
                        terms.append(f"((6'd{k} == {off} + 6'd{m}) && 6'd{m} < 6'(c{i}_f_cnt)) ? c{i}_f_{f}_{m}")
                    if terms:
                        e = " : ".join(terms) + f" : ({e})"
                cands.append({"name": f"g_{f}_{k}", "reg": f"f_{f}_{k}", "expr": e})
    # the components' own facts: a count at most the capacity, the entries above the count 0
    invs = []
    for i, p in enumerate(vec):
        cw = abs_dsl.cw(p["cap_f"])
        invs.append({"name": f"cnt_c{i}", "expr": f"c{i}_f_cnt <= {cw}'d{p['cap_f']}"})
        if p["data_f"] == "unchanged":
            for m in range(p["cap_f"]):
                for f, w in F:
                    invs.append({"name": f"zero_c{i}_{f}_{m}", "expr": f"({cw}'d{m} < c{i}_f_cnt) || c{i}_f_{f}_{m} == {w}'d0"})
    P = {"spec": g.product_spec(gstep), "clk": "clk_i", "slots": slots, "asm": "ev_ok", "candidates": cands, "invariants": invs}
    json.dump(P, open(os.path.join(d, "product.json"), "w"), indent=1)
    r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_product.py"), os.path.join(d, "product.json"), base,
                        "abs_sys", d], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"abs_product failed: {r.stdout}{r.stderr}")
    files = os.path.join(d, "files.f")
    open(files, "w").write(os.path.join(d, "prod.sv") + "\n")
    LHD = os.environ["LHD"]
    w = os.path.join(d, "w")
    shutil.rmtree(w, ignore_errors=True)
    c1 = subprocess.run([LHD, "compile", os.path.join(d, "prod.sv"), "--reader", "yosys-slang", "--top", "abs_sys",
                         "--set", "yosys.setundef=zero", "--emit-dir", f"lg:{w}/lg", "--workdir", f"{w}/wc"],
                        capture_output=True, text=True)
    c2 = subprocess.run([LHD, "compile", f"lg:{w}/lg", "--top", "abs_sys", "--workdir", f"{w}/we", "--emit-dir",
                         f"lean:{d}/lean", "--set", "formal.lean.mode=verified_compiler", "--set", "formal.lean.max_width=0"],
                        capture_output=True, text=True)
    if c1.returncode or c2.returncode:
        raise SystemExit(f"lhd failed in {d}: {c1.stdout[-800:]}{c2.stdout[-800:]}")
    return os.path.join(d, "lean", "abs_sys.dcert"), os.path.join(d, "lean", "abs_sys_io.json"), files, cands


def check(task, vec, d):
    """G on the abstract system: rIC3 on p_ok under p_asm (rst_ni held). (verdict, witness tsv)."""
    dc, io, files, cands = system(task, vec, d)
    r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_ic3.py"), "abs_sys", io, os.path.join(d, "ic3"),
                        "-F", files, "--props", "p_ok", "--asm", "p_asm", "--hold", "rst_ni=1", "--seeded",
                        "--time-limit", str(task.get("time_limit", 120))], capture_output=True, text=True)
    res = json.load(open(os.path.join(d, "ic3", "ic3.json")))
    last = res["rounds"][-1] if res["rounds"] else {"result": "unknown"}
    if last["result"] == "proved":
        return "holds", None, res
    if "p_ok" in res["dropped"]:
        return "fails", res["dropped"]["p_ok"]["witness"], res
    return "unknown", None, res


def replays(task, vec, d, stim):
    """Is the abstract trace still a counterexample of the system at `vec`? (asm on every row,
    p_ok fails at its last row)."""
    dc, io, files, _ = system(task, vec, d)
    out = os.path.join(d, "replay")
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_sim.py"), "abs_sys", io, out, "-F", files, "--stim", stim,
                    "--hold", "rst_ni=1", "--watch", "p_asm,p_ok"], capture_output=True, text=True)
    s = json.load(open(os.path.join(out, "sim.json")))
    fz = s["first_zero"]
    rows = sum(1 for l in open(stim)) - 1
    asm_ok = fz.get("p_asm") is None or fz["p_asm"] >= rows - 1 and fz.get("p_ok") is not None and fz["p_asm"] > fz["p_ok"]
    return fz.get("p_asm") is None and fz.get("p_ok") is not None


def main(argv):
    task = json.load(open(argv[1]))
    out = os.path.abspath(argv[2])
    os.makedirs(out, exist_ok=True)
    comps = task["components"]
    faithful = [c["faithful"] for c in comps]
    capmax = task.get("capmax", 4)
    vec = [pt("bag", "free", capmax) for _ in comps]
    steps, n = [], 0
    while True:
        n += 1
        v, wit, res = check(task, vec, os.path.join(out, f"s{n}"))
        step = {"step": n, "phase": "refine", "vector": copy.deepcopy(vec), "goal": v, "ic3_wall_s": res["wall_s"],
                "witness": wit}
        if v != "fails":
            steps.append(step)
            break
        chosen = None
        for axis in AXES:
            for i in range(len(vec)):
                q = finer(vec[i], axis)
                if q is None or not le(faithful[i], q):
                    continue
                trial = copy.deepcopy(vec)
                trial[i] = q
                if not replays(task, trial, os.path.join(out, f"s{n}_try_{comps[i]['name']}_{axis}"), wit):
                    chosen = (i, axis, q)
                    break
            if chosen:
                break
        step["refined"] = None if not chosen else {"component": comps[chosen[0]]["name"], "axis": chosen[1], "to": chosen[2]}
        steps.append(step)
        if not chosen:
            break
        vec[chosen[0]] = chosen[2]
    # coarsen (local maximality)
    if steps[-1]["goal"] == "holds":
        changed = True
        while changed:
            changed = False
            for i in range(len(vec)):
                for axis in AXES:
                    q = coarser(vec[i], axis, capmax)
                    if q is None:
                        continue
                    trial = copy.deepcopy(vec)
                    trial[i] = q
                    n += 1
                    v, wit, res = check(task, trial, os.path.join(out, f"s{n}"))
                    steps.append({"step": n, "phase": "coarsen", "component": comps[i]["name"], "axis": axis,
                                  "vector": trial, "goal": v, "witness": wit, "ic3_wall_s": res["wall_s"]})
                    if v == "holds":
                        vec = trial
                        changed = True
    final = {"vector": vec, "goal_holds": steps[-1]["goal"] == "holds" or any(s["goal"] == "holds" for s in steps)}
    # the trusted check of the final vector: Houdini on p_ok and G's candidate equalities
    if final["goal_holds"]:
        d = os.path.join(out, "final")
        dc, io, files, cands = system(task, vec, d)
        r = subprocess.run([os.path.join(os.environ["SYM_NAT"], "sym_verify"), dc, f"conj:{d}/cands.conj", "houdini",
                            "asm:p_asm", f"solver:{os.environ['SYM_NAT']}/cadical", f"work:{d}/work"],
                           capture_output=True, text=True)
        final["trusted"] = (r.stdout.strip().splitlines() or [""])[-1]
        final["houdini"] = abs_search.houdini_table(f"{d}/work")
    json.dump({"task": task, "steps": steps, "final": final}, open(os.path.join(out, "cegar.json"), "w"), indent=1)
    with open(os.path.join(out, "adequacy.tsv"), "w") as f:
        f.write("step\tphase\tvector\tgoal\tchange\twitness\n")
        for s in steps:
            vecs = " | ".join(f"{c['name']}:{p['order_f']},{p['data_f']},{p['cap_f']}" for c, p in zip(comps, s["vector"]))
            ch = s.get("refined") or ({"component": s.get("component"), "axis": s.get("axis")} if s["phase"] == "coarsen" else None)
            f.write(f"{s['step']}\t{s['phase']}\t{vecs}\t{s['goal']}\t{json.dumps(ch)}\t{s.get('witness') or '-'}\n")
    print(json.dumps(final["vector"]), final.get("trusted", ""))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
