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

A mixed system (`"system": true`, `sys_main`): components of any families (a design family's module
loaded from `family_modules`), events that step one or several components at once (a wire steps both
ends; each response word comes from the system's inputs or from another component's presented word,
or from a free input when that component's point presents no such word), and a goal of any family
over the events. The same loop over every component's lattice (each axis it names); the final
vector's goal check is IC3 with its proof certified by certifaiger (rIC3 `--certify`).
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
                         "--set", "yosys.setundef=zero", "--set", "yosys.split_registers=false", "--emit-dir", f"lg:{w}/lg", "--workdir", f"{w}/wc"],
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


# ---------------------------------------------------------------------------------------------
# mixed systems: components of any families, events that step several of them


SYS_DOC = """A mixed system's task (`"system": true`):
  {"system": true, "family_modules": [<file.py, relative to the task file>...],
   "components": [{"name": c, "family": <family>, "params": {...}, "faithful": <point>, "start": <point>,
                   "caps": {<numeric axis>: <largest>}, "axes": [<axes to search>], "free": {<reg>: <input>}}],
   "inputs": [[<name>, <width>]...],
   "events": [{"name": e, "steps": [{"comp": c, "chan": <channel>, "resp": {<spec input>: <source>...}}]}],
   "goal": {"family": <family>, "params": {...}, "point": <point>, "free_init": [{"reg", "cond", "expr"}],
            "slots": [{"chan": <goal channel>, "event": e, "resp": [<word>...], "obs": [<word>...]}]},
   "time_limit": <s>}
A source is `in:<input>`, `<comp>.<output>` (the component's presented word; when its point presents no
such word, the next alternative after `|` is taken, a free input), or `pick:` (a bag pop's pick: a free
input of its own). A goal word is `in:<input>` or `out:<comp>_<output>`. A component register named in
`free` starts at that input's value (cycle 0) and is kept after, as a free start value the map gives."""


def load_families(task):
    for m in task.get("family_modules", []):
        abs_dsl.load_family_module(os.path.join(task.get("_dir", "."), m))


def comp_lattice(c):
    return abs_dsl.FAMILIES[c["family"]](c["params"]).lattice()


def sys_le(c, p, q):
    return comp_lattice(c).le(p, q)


def sys_system(task, vec, d):
    """The abstract system of a mixed task at `vec` ({comp: point}) and the product with the goal;
    returns (dcert, io, files)."""
    os.makedirs(d, exist_ok=True)
    comps = task["components"]
    events = task["events"]
    EW = max(1, len(events).bit_length())
    ins = [("ev", EW)] + [tuple(x) for x in task.get("inputs", [])]
    free_words = []
    mods, L, asm = [], [], []
    specs = {}
    for c in comps:
        fam = abs_dsl.FAMILIES[c["family"]](c["params"])
        sp = fam.spec(f"cs_{c['name']}", vec[c["name"]])
        specs[c["name"]] = sp
        mods.append(sp.step_verilog())
    outs = {cn: {n: w for n, w, _ in sp.outs} for cn, sp in specs.items()}

    def source(src, w, tag):
        for alt in src.split("|"):
            if alt.startswith("in:"):
                return alt[3:]
            if alt == "pick:" or alt.startswith("free:"):
                break
            cn, o = alt.split(".", 1)
            if o in outs.get(cn, {}):
                return f"{cn}_{o}"
        nm = f"fw_{tag}"
        free_words.append((nm, w))
        return nm

    body, routed = [], set()
    # every component's registers and outputs first: an instance may read another's outputs
    for c in comps:
        cn, sp = c["name"], specs[c["name"]]
        for n, w in sp.regs:
            body.append(f"  reg [{w - 1}:0] {cn}_{n};")
            body.append(f"  wire [{w - 1}:0] {cn}_nx_{n};")
        for n, w, _ in sp.outs:
            body.append(f"  wire [{w - 1}:0] {cn}_{n};")
    for c in comps:
        cn, sp = c["name"], specs[c["name"]]
        selw = dict(sp.inputs)["sel"]
        chans = {ch["name"]: int(ch["sel"].split("=")[1]) for ch in sp.chans}
        noop = (1 << selw) - 1
        if noop in chans.values():
            raise SystemExit(f"component {cn}: no free sel value for the stutter")
        # which channel this component takes in each event, and its response words
        selx = f"{selw}'d{noop}"
        for j, e in enumerate(reversed(events)):
            jj = len(events) - 1 - j
            for st in e["steps"]:
                if st["comp"] == cn:
                    selx = f"(ev == {EW}'d{jj}) ? {selw}'d{chans[st['chan']]} : ({selx})"
        conns = [f".sel({selx})"]
        for n, w in sp.inputs:
            if n == "sel":
                continue
            # the word this input takes: from the event that names it (its own free word otherwise)
            terms, default = [], None
            for jj, e in enumerate(events):
                for st in e["steps"]:
                    if st["comp"] == cn and n in st.get("resp", {}):
                        src = source(st["resp"][n], w, f"{e['name']}_{cn}_{n}")
                        # the routed word, for the goal's slots (`out:rw_<event>_<comp>_<input>`)
                        body.append(f"  wire [{w - 1}:0] rw_{e['name']}_{cn}_{n} = {w}'({src});")
                        routed.add(f"rw_{e['name']}_{cn}_{n}")
                        terms.append((jj, src))
            if not terms:
                default = source("free:", w, f"{cn}_{n}")
                conns.append(f".{n}({default})")
                continue
            x = f"{w}'d0"
            for jj, src in reversed(terms):
                x = f"(ev == {EW}'d{jj}) ? {w}'({src}) : ({x})"
            conns.append(f".{n}({x})")
        free = c.get("free", {})
        for n, w in sp.regs:
            cur = f"{cn}_{n}" if n not in free else f"(started_q ? {cn}_{n} : {w}'({free[n]}))"
            conns.append(f".{n}({cur})")
            conns.append(f".nx_{n}({cn}_nx_{n})")
        conns += [f".{n}({cn}_{n})" for n, _, _ in sp.outs]
        body.append(f"  cs_{cn}_step u_{cn} ({', '.join(conns)});")
        body.append("  always @(posedge clk_i) begin")
        for n, _ in sp.regs:
            body.append(f"    {cn}_{n} <= {cn}_nx_{n};")
        body.append("  end")
        allow = {ch["name"]: ch["allow"] for ch in sp.chans}
        for jj, e in enumerate(events):
            for st in e["steps"]:
                if st["comp"] == cn:
                    a = allow[st["chan"]]
                    a = f"!{cn}_{a[1:]}" if a.startswith("!") else f"(|{cn}_{a})"
                    asm.append(f"(ev != {EW}'d{jj} || {a})")
    hdr = ["module abs_sys (", "  input clk_i", "  input rst_ni"]
    hdr += [f"  input [{w - 1}:0] {n}" for n, w in ins] + [f"  input [{w - 1}:0] {n}" for n, w in free_words]
    L = [hdr[0], ",\n".join(hdr[1:]), ");", "  reg started_q;", "  always @(posedge clk_i) started_q <= 1'b1;"]
    L += body
    L.append(f"  wire ev_ok = (ev < {EW}'d{len(events)}) && " + (" && ".join(asm) or "1'b1") + ";")
    L += ["// @PRODUCT@", "endmodule"]
    base = os.path.join(d, "base.sv")
    open(base, "w").write("\n".join(L) + "\n" + "\n".join(mods))
    G = task["goal"]
    g = abs_dsl.FAMILIES[G["family"]](G.get("params", {})).spec("cg_goal", G["point"])
    gstep = os.path.join(d, "cg_goal_step.sv")
    open(gstep, "w").write(g.step_verilog())
    names = [e["name"] for e in events]
    gw = dict(g.inputs)
    gw.update({n: w for n, w, _ in g.outs})

    def gword(word, w, tag):
        """A goal word: the first alternative that exists (`out:<comp>_<output>` of a component whose
        point presents it, `out:rw_...` a routed word, `in:<input>`), else a free word."""
        for alt in word.split("|"):
            if alt.startswith("in:"):
                return alt
            if alt.startswith("out:"):
                nm = alt[4:]
                if nm in routed or any(nm == f"{cn}_{o}" for cn, os_ in outs.items() for o in os_):
                    return alt
        free_words.append((f"gw_{tag}", w))
        return f"in:gw_{tag}"

    gch = {ch["name"]: ch for ch in g.chans}
    slots = []
    for sl in G["slots"]:
        x = {"chan": sl["chan"], "fire": f"in:ev=={names.index(sl['event'])}"}
        ch = gch[sl["chan"]]
        if sl.get("resp"):
            x["resp"] = [gword(wd, gw[ch["resp"][k]], f"{sl['chan']}_{k}") for k, wd in enumerate(sl["resp"])]
        if sl.get("obs"):
            x["obs"] = [gword(wd, gw[ch["obs"][k]], f"{sl['chan']}_o{k}") for k, wd in enumerate(sl["obs"])]
        slots.append(x)
    # the free words the goal's slots added become inputs of the system (the module header)
    hdr2 = [f"  input [{w - 1}:0] {n}" for n, w in free_words if n.startswith("gw_")]
    if hdr2:
        text = open(base).read().replace("\n);\n  reg started_q;", ",\n" + ",\n".join(hdr2) + "\n);\n  reg started_q;", 1)
        open(base, "w").write(text)
    P = {"spec": g.product_spec(gstep), "clk": "clk_i", "slots": slots, "asm": "ev_ok", "candidates": [], "invariants": [],
         "free_init": G.get("free_init", [])}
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
                         "--set", "yosys.setundef=zero", "--set", "yosys.split_registers=false", "--emit-dir", f"lg:{w}/lg", "--workdir", f"{w}/wc"],
                        capture_output=True, text=True)
    c2 = subprocess.run([LHD, "compile", f"lg:{w}/lg", "--top", "abs_sys", "--workdir", f"{w}/we", "--emit-dir",
                         f"lean:{d}/lean", "--set", "formal.lean.mode=verified_compiler", "--set", "formal.lean.max_width=0"],
                        capture_output=True, text=True)
    if c1.returncode or c2.returncode:
        raise SystemExit(f"lhd failed in {d}: {c1.stdout[-800:]}{c2.stdout[-800:]}")
    return os.path.join(d, "lean", "abs_sys.dcert"), os.path.join(d, "lean", "abs_sys_io.json"), files


def sys_check(task, vec, d, certify=False):
    """The goal on the mixed system: rIC3 (IC3) on p_ok under p_asm. (verdict, witness, record)."""
    dc, io, files = sys_system(task, vec, d)
    tl = str(task.get("time_limit", 120))
    if certify:
        # the final vector: plain IC3 with the proof certified by certifaiger (rIC3 --certify)
        os.makedirs(os.path.join(d, "ic3c"), exist_ok=True)
        subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_ic3.py"), "abs_sys", io, os.path.join(d, "ic3c"),
                        "-F", files, "--props", "p_ok", "--asm", "p_asm", "--hold", "rst_ni=1", "--engine", "ic3",
                        "--time-limit", tl, "--certify"], capture_output=True, text=True)
        res = json.load(open(os.path.join(d, "ic3c", "ic3.json")))
        return res["props"].get("p_ok"), None, res
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_ic3.py"), "abs_sys", io, os.path.join(d, "ic3"),
                    "-F", files, "--props", "p_ok", "--asm", "p_asm", "--hold", "rst_ni=1", "--seeded",
                    "--time-limit", tl], capture_output=True, text=True)
    res = json.load(open(os.path.join(d, "ic3", "ic3.json")))
    last = res["rounds"][-1] if res["rounds"] else {"result": "unknown"}
    if last["result"] == "proved":
        return "holds", None, res
    if "p_ok" in res["dropped"]:
        return "fails", res["dropped"]["p_ok"]["witness"], res
    return "unknown", None, res


def sys_replays(task, vec, d, stim):
    """Is the abstract trace still a counterexample at `vec`? Its inputs replayed on the refined
    system (the assumption on every row, p_ok failing). A refined point may present a word the
    coarse one took from a free input: the replay drives that input as the trace did, or 0."""
    dc, io, files = sys_system(task, vec, d)
    out = os.path.join(d, "replay")
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_sim.py"), "abs_sys", io, out, "-F", files, "--stim", stim,
                    "--hold", "rst_ni=1", "--watch", "p_asm,p_ok"], capture_output=True, text=True)
    s = json.load(open(os.path.join(out, "sim.json")))
    fz = s["first_zero"]
    return fz.get("p_asm") is None and fz.get("p_ok") is not None


def sys_main(task, out):
    """CEGAR on a mixed system: from each component's start point, refine on counterexamples (one
    axis step of one component, kept at least as coarse as its faithful point, the first under which
    the trace is no longer a counterexample), then coarsen to local maximality; the final vector's
    goal check is IC3 certified by certifaiger."""
    load_families(task)
    comps = task["components"]
    vec = {c["name"]: dict(c["start"]) for c in comps}
    lat = {c["name"]: comp_lattice(c) for c in comps}
    axes = {c["name"]: c.get("axes") or list(lat[c["name"]].axes) for c in comps}
    caps = {c["name"]: c.get("caps", {}) for c in comps}

    def finer(cn, p, ax):
        f = lat[cn].axes[ax].finer(p[ax])
        if f is None:
            return None
        q = dict(p, **{ax: f})
        faithful = next(c["faithful"] for c in comps if c["name"] == cn)
        return q if lat[cn].le(faithful, q) else None

    def coarser(cn, p, ax):
        A = lat[cn].axes[ax]
        cv = A.coarser(p[ax])
        if cv is None or (A.numeric and int(cv) > int(caps[cn].get(ax, cv))):
            return None
        return dict(p, **{ax: cv})

    steps, n = [], 0
    while True:
        n += 1
        v, wit, res = sys_check(task, vec, os.path.join(out, f"s{n}"))
        step = {"step": n, "phase": "refine", "vector": copy.deepcopy(vec), "goal": v, "ic3_wall_s": res["wall_s"], "witness": wit}
        if v != "fails":
            steps.append(step)
            break
        chosen = None
        for c in comps:
            cn = c["name"]
            for ax in axes[cn]:
                q = finer(cn, vec[cn], ax)
                if q is None:
                    continue
                trial = dict(copy.deepcopy(vec), **{cn: q})
                if not sys_replays(task, trial, os.path.join(out, f"s{n}_try_{cn}_{ax}"), wit):
                    chosen = (cn, ax, q)
                    break
            if chosen:
                break
        step["refined"] = None if not chosen else {"component": chosen[0], "axis": chosen[1], "to": chosen[2][chosen[1]]}
        steps.append(step)
        if not chosen:
            break
        vec[chosen[0]] = chosen[2]
    if steps[-1]["goal"] == "holds":
        changed = True
        while changed:
            changed = False
            for c in comps:
                cn = c["name"]
                for ax in axes[cn]:
                    q = coarser(cn, vec[cn], ax)
                    if q is None:
                        continue
                    trial = dict(copy.deepcopy(vec), **{cn: q})
                    n += 1
                    v, wit, res = sys_check(task, trial, os.path.join(out, f"s{n}"))
                    steps.append({"step": n, "phase": "coarsen", "component": cn, "axis": ax, "to": q[ax], "vector": trial,
                                  "goal": v, "witness": wit, "ic3_wall_s": res["wall_s"]})
                    if v == "holds":
                        vec = trial
                        changed = True
    final = {"vector": vec, "goal_holds": any(s["goal"] == "holds" for s in steps) and steps[-1]["phase"] in ("refine", "coarsen")}
    if final["goal_holds"]:
        v, _, res = sys_check(task, vec, os.path.join(out, "final"), certify=True)
        final["trusted"] = f"IC3 {v}" + (" (certificate checked by certifaiger)" if res.get("certified") else
                                         f" (certifaiger: {res.get('certified')})")
        final["certified"] = res.get("certified")
        final["ic3_wall_s"] = res.get("wall_s")
    json.dump({"task": task, "steps": steps, "final": final}, open(os.path.join(out, "cegar.json"), "w"), indent=1)
    with open(os.path.join(out, "adequacy.tsv"), "w") as f:
        f.write("step\tphase\tvector\tgoal\tchange\twitness\n")
        for st in steps:
            vs = " | ".join(f"{cn}:" + ",".join(f"{k}={v}" for k, v in sorted(p.items())) for cn, p in st["vector"].items())
            ch = st.get("refined") or ({"component": st.get("component"), "axis": st.get("axis"), "to": st.get("to")}
                                       if st["phase"] == "coarsen" else None)
            f.write(f"{st['step']}\t{st['phase']}\t{vs}\t{st['goal']}\t{json.dumps(ch)}\t{st.get('witness') or '-'}\n")
    print(json.dumps(final["vector"]), final.get("trusted", ""))
    return 0


def main(argv):
    task = json.load(open(argv[1]))
    task["_dir"] = os.path.dirname(os.path.abspath(argv[1]))   # family modules are relative to the task
    out = os.path.abspath(argv[2])
    os.makedirs(out, exist_ok=True)
    if task.get("system"):
        return sys_main(task, out)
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
