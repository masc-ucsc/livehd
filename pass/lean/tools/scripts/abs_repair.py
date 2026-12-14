#!/usr/bin/env python3
"""abs_repair.py -- repair a candidate map and invariant from counterexamples to induction.

Houdini (`sym_verify conj:<spec> houdini`) keeps the largest inductive subset of a candidate set.
When the product's refinement conjunct (`ok`) is dropped, the candidate set holds no inductive
strengthening of it: some fact is missing, or a candidate states a true fact in a form that is not
inductive with the rest. Each dropped line comes with a counterexample to induction
(`<work>/cti_r<round>_<line>.txt`): a state at cycle 0 where every kept line holds, the inputs of
cycles 0 and 1, and the lines false at cycle 1. This module reads those files and proposes
strengthenings; the loop (`repair_loop`) rebuilds the product with them and runs Houdini again,
until every target line (`ok`, or one per interface constraint) is kept or no operator proposes
anything new. The same operators repair progress: a `sym_refmap` counterexample of a failed rank
obligation (`cti_rankLt_<chan>.txt`, read by `read_cti`) is a state the invariant allows where the
channel is stuck. It is untrusted search: only the checkers' final verdicts count (Houdini's kept
set, then `sym_refmap refmap`).

The operators, each generic (a design's driver may add its own):
- `split`: a dropped line whose Boolean is a conjunction (`A && B`), a guarded conjunction
  (`!g || (A && B)`, `g ? (A && B) : (C && D)`) or an implication chain is replaced by its parts,
  each under the same guard: a part that is inductive with the rest survives the next round, the
  others are dropped alone. A line split once is not split again.
- `consts`: a register slice whose value is the same on every state the cheap oracle reached
  (`slice_probe`, `mine_consts`), and differs at the counterexample's cycle-0 state, gives the line
  `slice == value` (the counterexample is then excluded). Guarded variants: under a guard (a one-bit
  slice or its negation, a wider slice zero or nonzero), `!guard || slice == value` when every
  simulated state where the guard holds has that value; per fact the guards that hold on the most
  samples are proposed.
- `retry`: lines dropped in an earlier round are offered again (a new line may make them inductive).

Register slices are named as the certificate's `_io.json` names its flops (`a.b.reg[hi:lo]`, a
single bit `a.b.reg[k]`, a whole register `a.b.reg`); their Verilog is `W'(a.b.reg >> lo)` for a
slice of a packed register (`vslice`), so a line reads the RTL by hierarchical names, as every
observer of the product does. A slice of an unpacked array does not build; `slice_probe` drops it
from the probe, and the product builder would reject a line that reads one (never trusted).

    abs_repair.py cti <cti file>                   (print a counterexample as JSON)
    abs_repair.py split '<verilog boolean>'        (print its parts)
"""
import hashlib
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

# ---------------------------------------------------------------------------------------------
# counterexamples to induction


def _hexval(s):
    """`8'hfc` -> (8, 252)."""
    m = re.fullmatch(r"(\d+)'h([0-9a-fA-F]+)", s.strip())
    if not m:
        raise ValueError(f"cannot read value {s}")
    return int(m.group(1)), int(m.group(2), 16)


def _inputs(line):
    out = {}
    for w in line.split():
        if "=" in w:
            k, v = w.split("=", 1)
            out[k] = int(v)
    return out


def _names(line):
    m = re.search(r"\[(.*)\]", line)
    return [x.strip() for x in m.group(1).split(",") if x.strip()] if m else []


def read_cti(path):
    """A Houdini counterexample file (or a `sym_refmap` counterexample of a step obligation, whose
    implementation state at cycle n is read the same way) as a dict: `target`, `false0`, `false1` (line names), `in0`,
    `in1` (nonzero inputs by name), `changed` ({register: (v0, v1)}), `state0` ({printed name:
    (width, value)}) and `regs0` ({register base name: value}: the slices and the merged single
    bits of each register put back at their bit positions)."""
    lines = open(path).read().splitlines()
    cti = {"target": "", "false0": [], "false1": [], "in0": {}, "in1": {}, "changed": {}, "state0": {}, "regs0": {}}
    sec = None
    for l in lines:
        if l.startswith("counterexample to induction for "):
            cti["target"] = l[len("counterexample to induction for "):].strip()
        elif l.startswith("conjuncts FALSE at cycle 0"):
            cti["false0"] = _names(l)
        elif l.startswith("conjuncts FALSE at cycle 1"):
            cti["false1"] = _names(l)
        elif l.startswith("nonzero inputs, cycle 0:"):
            cti["in0"] = _inputs(l.split(":", 1)[1])
        elif l.startswith("nonzero inputs, cycle 1:"):
            cti["in1"] = _inputs(l.split(":", 1)[1])
        elif l.startswith("registers that change"):
            sec = "changed"
        elif l.startswith("state at cycle 0") or l.startswith("implementation state at cycle n"):
            # a Houdini counterexample's state, or a `sym_refmap` counterexample's implementation state
            sec = "state"
        elif l.startswith("counterexample for "):
            cti["target"] = l[len("counterexample for "):].strip()
            sec = None
        elif l.startswith("map at cycle n") or l.startswith("spec registers where"):
            sec = None
        elif sec == "changed" and ": " in l and "->" in l:
            n, vv = l.strip().rsplit(": ", 1)
            a, b = vv.split("->")
            cti["changed"][n] = (_hexval(a)[1], _hexval(b)[1])
        elif sec == "state" and " = " in l:
            n, v = l.strip().split(" = ", 1)
            cti["state0"][n] = _hexval(v)
    for n, (w, v) in cti["state0"].items():
        base, hi, lo = split_name(n)
        cti["regs0"][base] = cti["regs0"].get(base, 0) | (v << (lo or 0))
    return cti


def split_name(n):
    """`a.b.reg[9:4]` -> ('a.b.reg', 9, 4); `a.b.reg[3]` -> ('a.b.reg', 3, 3); `a.b.reg` ->
    ('a.b.reg', None, None). Only a trailing range counts (`gen[0].x` is a name)."""
    m = re.fullmatch(r"(.*)\[(\d+)(?::(\d+))?\]", n)
    if not m:
        return n, None, None
    hi = int(m.group(2))
    lo = int(m.group(3)) if m.group(3) is not None else hi
    return m.group(1), hi, lo


def slice_value(regs, name):
    """The value of flop slice `name` in a register valuation (`read_cti`'s `regs0`)."""
    base, hi, lo = split_name(name)
    v = regs.get(base, 0)
    if hi is None:
        return v
    return (v >> lo) & ((1 << (hi - lo + 1)) - 1)


def vslice(name, width_of):
    """The Verilog of flop slice `name`: the register shifted to the slice and cut to its width.
    `width_of(base)` is the register's full width."""
    base, hi, lo = split_name(name)
    if hi is None:
        return base
    w = hi - lo + 1
    return f"{w}'({width_of(base)}'({base}) >> {lo})"


def reg_widths(flops):
    """{register base name: full width} from a certificate's flop list [(name, width)]."""
    W = {}
    for n, w in flops:
        base, hi, lo = split_name(n)
        W[base] = max(W.get(base, 0), (hi + 1) if hi is not None else w)
    return W


# ---------------------------------------------------------------------------------------------
# splitting a Verilog Boolean into its parts


def _strip(e):
    """Drop parentheses that enclose the whole expression."""
    e = e.strip()
    while e.startswith("(") and _close(e, 0) == len(e) - 1:
        e = e[1:-1].strip()
    return e


def _close(e, i):
    d = 0
    for j in range(i, len(e)):
        if e[j] in "([{":
            d += 1
        elif e[j] in ")]}":
            d -= 1
            if d == 0:
                return j
    return -1


def _top(e, op):
    """Split `e` on the operator `op` at parenthesis depth 0."""
    parts, d, start, j = [], 0, 0, 0
    while j < len(e):
        c = e[j]
        if c in "([{":
            d += 1
        elif c in ")]}":
            d -= 1
        elif d == 0 and e.startswith(op, j):
            parts.append(e[start:j])
            start = j + len(op)
            j += len(op)
            continue
        j += 1
    parts.append(e[start:])
    return [p.strip() for p in parts]


def _ternary(e):
    """`c ? a : b` at depth 0 -> (c, a, b), else None."""
    d, q = 0, None
    for j, c in enumerate(e):
        if c in "([{":
            d += 1
        elif c in ")]}":
            d -= 1
        elif d == 0 and c == "?" and q is None:
            q = j
        elif d == 0 and c == ":" and q is not None:
            # a ':' inside a part-select is at depth > 0; the first one at depth 0 closes the ternary
            # only when no nested '?' is open
            inner = e[q + 1:j]
            if inner.count("?") == inner.count(":"):
                return e[:q].strip(), inner.strip(), e[j + 1:].strip()
    return None


def conjuncts(e):
    """The parts of a Verilog Boolean `e`, each a Boolean whose conjunction is `e`:
    `A && B` -> A, B; `X || (A && B)` -> X || A, X || B (X any disjunct); `c ? A : B` -> c ? a : 1'b1
    for each part a of A and c ? 1'b1 : b for each part b of B. Parts are split again, so nested
    forms flatten. A Boolean with no such form is its own only part."""
    e = _strip(e)
    ps = _top(e, "&&")
    if len(ps) > 1:
        out = []
        for p in ps:
            out += conjuncts(p)
        return out
    ds = _top(e, "||")
    if len(ds) > 1:
        # distribute over the one disjunct that splits (the guard is the rest)
        for k, d in enumerate(ds):
            sub = conjuncts(d)
            if len(sub) > 1:
                rest = " || ".join(f"({x})" for i, x in enumerate(ds) if i != k)
                return [f"{rest} || ({s})" for s in sub]
        return [e]
    t = _ternary(e)
    if t:
        c, a, b = t
        pa, pb = conjuncts(a), conjuncts(b)
        if len(pa) > 1 or len(pb) > 1:
            out = [f"({c}) ? ({x}) : 1'b1" for x in pa if _strip(x) not in ("1'b1", "1")]
            out += [f"({c}) ? 1'b1 : ({x})" for x in pb if _strip(x) not in ("1'b1", "1")]
            return out
    return [e]


# ---------------------------------------------------------------------------------------------
# mining from simulated states


def slice_observers(flops, skip=("ss_",), prefix="fs"):
    """One observer per flop slice of a certificate's flop list [(name, width)]: [(output name,
    width, Verilog, slice name)], the Verilog by `vslice`. Flops whose name starts with a `skip`
    prefix (the product's spec copy) are left out."""
    W = reg_widths(flops)
    out = []
    for k, (n, w) in enumerate(flops):
        if any(n.startswith(p) for p in skip) or w > 64:
            continue
        out.append((f"{prefix}{k}", w, vslice(n, W.__getitem__), n))
    return out


def samples_of(records, obs):
    """The cheap oracle's `--record 1:<outs>` rows as samples {slice name: value}."""
    names = [o[3] for o in obs]
    return [dict(zip(names, r)) for r in records]


def guards_of(obs):
    """Guard predicates over slices: (name, Verilog, test on a sample). A one-bit slice g gives g
    and !g; a wider slice r gives r != 0 and r == 0."""
    G = []
    for _, w, v, n in obs:
        if w == 1:
            G.append((n, v, lambda s, n=n: s.get(n) == 1))
            G.append(("!" + n, f"!({v})", lambda s, n=n: s.get(n) == 0))
        else:
            G.append((n + "!=0", f"({v}) != 0", lambda s, n=n: s.get(n, 0) != 0))
            G.append((n + "==0", f"({v}) == 0", lambda s, n=n: s.get(n, 0) == 0))
    return G


def mine_consts(samples, names, guards=(), min_support=8):
    """Slices whose value is the same on every sample: {slice: value}; and per guard (name, Verilog,
    test), {(guard name, slice): (value, support)} over the samples the guard holds on (at least
    `min_support` of them), for slices not constant everywhere. `samples`: list of {name: v}."""
    const = {}
    for n in names:
        vals = {s[n] for s in samples if n in s}
        if len(vals) == 1:
            const[n] = vals.pop()
    gconst = {}
    for g, _, test in guards:
        sub = [s for s in samples if test(s)]
        if len(sub) < min_support or len(sub) == len(samples):
            continue
        for n in names:
            if n in const or n == g.lstrip("!").split("!=")[0].split("==")[0]:
                continue
            vals = {s[n] for s in sub if n in s}
            if len(vals) == 1:
                gconst[(g, n)] = (vals.pop(), len(sub))
    return const, gconst


# ---------------------------------------------------------------------------------------------
# the operators


def op_split(dropped, done):
    """`split`: [(parent, part name, part expr)] for each dropped line not split before (`done`)."""
    out = []
    for name, expr in dropped:
        if name in done:
            continue
        parts = conjuncts(expr)
        if len(parts) > 1:
            done.add(name)
            for k, p in enumerate(parts):
                out.append((name, f"{name}_p{k}", p))
    return out


def op_consts(cti, const, gconst, vexpr, guards, tried, per_fact=3):
    """`consts`: lines `slice == value` (and `!(guard) || slice == value`) false at the
    counterexample's cycle-0 state. `vexpr(slice)` is a slice's Verilog, `guards` the guard list
    (`guards_of`). Of the guards under which one slice keeps one value, the `per_fact` that hold on
    the most samples (the weakest) are proposed; [(name, expr)]."""
    regs = cti["regs0"]
    G = {g: (v, t) for g, v, t in guards}
    sval = {}

    def at(n):
        if n not in sval:
            sval[n] = slice_value(regs, n)
        return sval[n]

    out = []
    for n, v in sorted(const.items()):
        if at(n) != v:
            e = f"{vexpr(n)} == {v}"
            nm = _name("k", n, e)
            if nm not in tried:
                out.append((nm, e))
    sample = _Lazy(at)
    best = {}
    for (g, n), (v, sup) in sorted(gconst.items()):
        gv, test = G[g]
        if test(sample) and at(n) != v:
            e = f"!({gv}) || ({vexpr(n)} == {v})"
            nm = _name("kg", n, e)
            if nm not in tried:
                best.setdefault((n, v), []).append((-sup, nm, e))
    for k in sorted(best):
        out += [(nm, e) for _, nm, e in sorted(best[k])[:per_fact]]
    return out


class _Lazy(dict):
    """A sample whose values are read on demand (the counterexample's slices)."""

    def __init__(self, f):
        super().__init__()
        self.f = f

    def get(self, k, d=None):
        return self.f(k)


# ---------------------------------------------------------------------------------------------
# the slice probe: every flop slice as an observer, recorded on the cheap oracle's runs


def slice_probe(obs_sv, module, io_json, files_f, out, runs, skip=("ss_",)):
    """Record every flop slice on simulated runs. `obs_sv`: the observed top (module `module`),
    `io_json` its certificate's sidecar (the flop names), `files_f` the source list it is built
    from; `runs`: one abs_sim.py argument list per run (seed, holds, master, cycles). Writes
    <out>/probe.sv (the top with one observer per slice, `slice_observers`), and returns
    (observers, samples). A slice whose Verilog does not build (a slice of an unpacked array) is
    dropped and the probe rebuilt: Verilator's error names the line, or the declaration of the
    register it reads, or (when Verilator emits C++ that does not compile) the observer in the
    quoted C++ line."""
    io = json.load(open(io_json))
    flops = [(f["name"], f["width"]) for f in io["flops"]]
    obs = slice_observers(flops, skip)
    os.makedirs(out, exist_ok=True)
    probe = os.path.join(out, "probe.sv")
    srcs = [l for l in open(files_f).read().splitlines() if l.strip() and os.path.realpath(l) != os.path.realpath(obs_sv)]
    pf = os.path.join(out, "files.f")
    open(pf, "w").write("\n".join(srcs + [os.path.abspath(probe)]) + "\n")
    samples = []
    for k, args in enumerate(runs):
        for attempt in range(12):
            subprocess.run([sys.executable, "-I", os.path.join(HERE, "sym_observe.py"), obs_sv, module, probe] +
                           [f"{n}:{w}={v}" for n, w, v, _ in obs], check=True, capture_output=True)
            sd = os.path.join(out, f"sim{k}")
            r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "abs_sim.py"), module, io_json, sd, "-F", pf] + args +
                               ["--record", "1:" + ",".join(n for n, _, _, _ in obs)], capture_output=True, text=True)
            if "verilator failed" not in r.stdout:
                break
            log = open(os.path.join(sd, "verilator.log")).read()
            bad = set()
            for f, ln in re.findall(r"(/[^\s:'\"]+\.s?v):(\d+):\d+", log):
                try:
                    src = open(f).read().splitlines()[int(ln) - 1]
                except (OSError, IndexError):
                    continue
                m = re.search(r"assign (fs\d+) =", src)
                if m:
                    bad.add(m.group(1))
                    continue
                ids = set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", src))
                bad |= {o[0] for o in obs if split_name(o[3])[0].split(".")[-1] in ids}
            # a Verilator that emits C++ for the slice and fails in the C++ compiler names the
            # observer in the quoted C++ line instead (`vlSelfRef.fs3 = ...`)
            known = {o[0] for o in obs}
            bad |= {n for n in re.findall(r"vlSelfRef\.(fs\d+)\s*=", log) if n in known}
            if not bad:
                raise SystemExit(f"slice_probe: the probe does not build (see {sd}/verilator.log)")
            obs = [o for o in obs if o[0] not in bad]
        S = json.load(open(os.path.join(sd, "sim.json")))
        samples += samples_of(S["records"].get("1", []), obs)
    return obs, samples


# ---------------------------------------------------------------------------------------------
# the loop


def repair_loop(pool, check, propose, max_rounds=12, log=None, targets=("ok",)):
    """The counterexample-driven loop. `pool`: {"cands": [...], "invs": [...]} (candidate
    equalities and invariant lines, each a dict with `name`); `check(pool, r)` builds the product
    with the pool and runs Houdini, returning (Houdini table {line: {verdict, round, reason}},
    the work directory with the CTI files); `propose(pool, table, work, r)` returns the new
    candidates and lines ({"cands": [...], "invs": [...], "notes": {...}}). The loop ends when every
    target line (the refinement conjunct `ok`, or one per interface constraint) is kept (the result
    is that round's table), or when no operator proposes anything new, or after `max_rounds`. Returns (table, work, rounds), `rounds` one record
    per round: the lines kept and dropped, the counterexample of `ok`, what was added and why."""
    rounds = []
    names = {c["name"] for c in pool["cands"]} | {i["name"] for i in pool["invs"]}
    H, work = {}, None
    for r in range(1, max_rounds + 1):
        H, work = check(pool, r)
        rec = {"round": r, "lines": len(pool["cands"]) + len(pool["invs"]) + 1,
               "kept": sum(1 for v in H.values() if v["verdict"] == "kept"),
               "dropped": sum(1 for v in H.values() if v["verdict"] == "dropped"),
               "ok": {t: H.get(t, {}).get("verdict", "?") for t in targets}}
        if all(v == "kept" for v in rec["ok"].values()):
            rounds.append(rec)
            break
        rec["cti"] = {}
        for t in targets:
            ctif = cti_file(work, t, H)
            if ctif:
                c = read_cti(ctif)
                rec["cti"][t] = {"file": ctif, "false_at_1": c["false1"], "changed": sorted(c["changed"])}
        new = propose(pool, H, work, r)
        add_c = [x for x in new.get("cands", []) if x["name"] not in names]
        add_i = [x for x in new.get("invs", []) if x["name"] not in names]
        names |= {x["name"] for x in add_c + add_i}
        rec["added"] = {"cands": [x["name"] for x in add_c], "invs": [x["name"] for x in add_i]}
        rec["notes"] = new.get("notes", {})
        rounds.append(rec)
        if log:
            log(rec)
        if not add_c and not add_i:
            break
        pool["cands"] += add_c
        pool["invs"] += add_i
    return H, work, rounds


def cti_file(work, line, H):
    """The counterexample file of a dropped line (the round Houdini dropped it in)."""
    v = H.get(line)
    if not v or v["verdict"] != "dropped":
        return None
    safe = re.sub(r"[^A-Za-z0-9_]", "_", line)
    f = os.path.join(work, f"cti_r{v['round']}_{safe}.txt")
    return f if os.path.exists(f) else None


def _name(kind, n, expr):
    """A line's name: its kind, the slice's last name, and a short hash of its Boolean (unique)."""
    return f"{kind}_{_ident(n)}_{hashlib.sha1(expr.encode()).hexdigest()[:6]}"


def _ident(n):
    return re.sub(r"[^A-Za-z0-9]+", "_", n.split(".")[-1] if n.count(".") < 2 else ".".join(n.split(".")[-2:])).strip("_")


def main(argv):
    if len(argv) >= 3 and argv[1] == "cti":
        c = read_cti(argv[2])
        print(json.dumps({k: v for k, v in c.items() if k != "state0"}, indent=1, default=str))
        return 0
    if len(argv) >= 3 and argv[1] == "split":
        for p in conjuncts(argv[2]):
            print(p)
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
