# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# /// script
# requires-python = ">=3.11"
# dependencies = ["python-sat==1.9.dev27"]
# ///
"""Compare free slot CNFs and removable, truth-derived wiring hints on revmap."""

import argparse
import csv
import hashlib
import json
import random
import time
from concurrent.futures import ProcessPoolExecutor
from itertools import combinations, permutations
from pathlib import Path

from pysat.solvers import Solver
from revmap_sat import (
    CELLS,
    COST,
    FUNCTIONS,
    LHD,
    LIB,
    SITE,
    Window,
    depths,
    evaluate,
    fanouts,
    identity,
    lhd,
    measure,
    prove,
    read_logic,
    reference_bounds,
    simulate,
    verilog,
)


class Factors:
    """Guess unordered pin groups from boundary truth only. Never prescribe a master.

    A leaf is a port name. An internal expression is a pair (tag, operands).
    Tags distinguish phases/functions that may need distinct physical producers.
    Only the operands become clauses. Equivalence is still checked on all rows.
    """

    def __init__(self, inputs, outputs, mask):
        self.x, self.y, self.mask = inputs, outputs, mask
        self.single = {}
        self.tables = {}
        self.used = {}
        self.roots = {}
        self.muxes = []
        # Small-window divisor index. Avoid factorial permutations of symmetric gates.
        for c, fns in FUNCTIONS.items():
            names = CELLS[c]["ins"]
            if len(fns) != 1 or len(names) < 2:
                continue
            bindings = permutations if c.startswith(("MUX", "AOI", "OAI")) else combinations
            for pins in bindings(inputs, len(names)):
                values = dict(zip(names, map(inputs.get, pins), strict=True))
                bits = evaluate(fns[0], values, mask)
                self.single.setdefault(bits, tuple(sorted(pins)))

    def match(self, truth, care):
        # Outside the care set the parent masks the child's value. Prefer a
        # compatible existing divisor so SAT gets a chance to share a producer.
        key = truth & care
        for bits, node in self.used.items():
            if bits & care == key:
                return node
        if care not in self.tables:
            table = {}
            for bits, pins in self.single.items():
                index = bits & care
                if index not in table or len(pins) < len(table[index][1]):
                    table[index] = (bits, pins)
            self.tables[care] = table
        return self.tables[care].get(key)

    def residual(self, truth, care, output):
        direct = self.match(truth, care)
        if direct:
            return direct
        # Look for parity with another boundary result and at most two leaves.
        # The residual may be complemented because SAT chooses both phases.
        for port, bits in self.y.items():
            if bits in (output, output ^ self.mask):
                continue
            for size in range(3):
                for pins in combinations([p for p, b in self.x.items() if b & care != care], size):
                    remainder = truth ^ bits
                    for p in pins:
                        remainder ^= self.x[p]
                    other = self.match(remainder, care) or self.match(self.mask ^ remainder, care)
                    if other:
                        return ("parity", (port, *pins, other))
        return None

    def factor(self, f):
        if f in self.single:
            return (f, self.single[f])
        for phase in (f, f ^ self.mask):
            for positive in (True, False):
                # Extract literals which must all hold whenever phase is true.
                care = self.mask
                pins = []
                for p, b in self.x.items():
                    literal = b if positive else self.mask ^ b
                    if phase & literal == phase:
                        pins.append(p)
                        care &= literal
                if not pins:
                    continue
                if care == phase:
                    return (f, tuple(pins))
                if positive:
                    term = self.residual(phase, care, f)
                    if term:
                        return (f, (*pins, term))
        # Shannon split. Each arm may reuse another output on just its half.
        for sel, bits in self.x.items():
            arms = []
            for care in (self.mask ^ bits, bits):
                arm = next((p for p, b in self.y.items() if b != f and not (b ^ f) & care), None)
                arm = arm or self.match(f, care)
                if not arm:
                    break
                arms.append(arm)
            if len(arms) == 2:
                for arm in arms:
                    if isinstance(arm, tuple):
                        self.used[arm[0]] = arm
                self.muxes.append((f, *arms, sel))
                return (f, (*arms, sel))
        return None

    def build(self):
        # Visit wider supports first so an arm can serve a smaller side output.
        def width(p):
            f = self.y[p]
            return sum(((f ^ (f >> (1 << k))) & ~b) != 0 for k, b in enumerate(self.x.values()))

        for p in sorted(self.y, key=width, reverse=True):
            self.roots[p] = self.factor(self.y[p])
        return all(self.roots.values())

    def variants(self):
        # Try a balanced split of a wide arm shared with an output. Expose
        # both halves to the select logic, leaving polarity and binding open.
        for f, lo, hi, sel in self.muxes:
            for wide, other in ((lo, hi), (hi, lo)):
                if not isinstance(wide, str):
                    continue
                pins = self.roots[wide][1]
                if len(pins) < 4 or not all(p in self.x for p in pins):
                    continue
                halves = (("left", pins[: len(pins) // 2]), ("right", pins[len(pins) // 2 :]))
                roots = self.roots.copy()
                roots[wide] = (self.y[wide], halves)
                for p, bits in self.y.items():
                    if bits == f:
                        roots[p] = (f, (("select", (*halves, sel)), other))
                yield "split", roots
        # Separate a port load from its internal uses. Opposite outputs can
        # share a producer with a unary stage on either phase.
        for p, q in combinations(self.y, 2):
            if self.y[p] ^ self.y[q] != self.mask:
                continue
            for source, sink in ((p, q), (q, p)):
                roots = self.roots.copy()
                roots[sink] = ("invert", (source,))
                yield "copy", roots
        yield "base", self.roots


def wiring(roots, copy_ports):
    """Topologically order a proposed grouping. Reject circular substitutions."""
    cache, stack, groups, ports = {}, set(), [], {}

    def visit(node):
        if isinstance(node, str):
            if node not in roots:
                return node
            if node in stack:
                raise ValueError("circular")
            stack.add(node)
            result = visit(roots[node])
            stack.remove(node)
            return result
        if node not in cache:
            pins = tuple(dict.fromkeys(visit(src) for src in node[1]))
            cache[node] = len(groups)
            groups.append(pins)
        return cache[node]

    try:
        for port in roots:
            ports[port] = visit(port)
    except ValueError:
        return None
    if copy_ports:
        internal = {p for pins in groups if len(pins) > 1 for p in pins}
        for port, i in ports.items():
            if i in internal and len(groups[i]) > 1:
                ports[port] = len(groups)
                groups.append(groups[i])
    return groups, ports


class Experiment(Window):
    def __init__(self, *args, mode):
        self.mode = mode
        super().__init__(*args)

    def limit(self, lits, bound):
        if self.mode == "pairwise" and bound == 1:
            for a, b in combinations(lits, 2):
                self.add(-a, -b)
        else:
            super().limit(lits, bound)

    def group(self, groups, ports):
        """Guard every heuristic constraint. Releasing the literal restores free SAT."""
        enable = self.var()
        for port, index in ports.items():
            self.add(-enable, self.drivers[port][self.nets[index][0]])
        if self.mode == "roots":
            return enable
        for i, sources in enumerate(groups):
            allowed = [src if isinstance(src, str) else self.nets[src][0] for src in sources]
            width = None
            if self.mode in ("groups", "arity", *VARIANTS):
                # A missing arity may use a wider gate with a repeated input.
                sizes = {len(CELLS[c]["ins"]) for c in self.cells[i]}
                width = min((n for n in sizes if n >= len(allowed)), default=0)
                self.add(-enable, *(g for c, g in self.cells[i].items() if len(CELLS[c]["ins"]) == width))
            if self.mode == "arity":
                continue
            # Open leaves all internal edges free. Only the slot's primary
            # inputs, input count and output assignments are prescribed.
            if self.mode != "allow":
                for src in allowed:
                    if self.mode != "open" or src in self.inputs:
                        self.add(-enable, *(pin[src] for pin in self.wires[i]))
            # If every pin is accounted for, exclusions are redundant. Compare
            # compact with portfolio to isolate their effect on propagation.
            if self.mode == "include" or (self.mode == "compact" and width == len(allowed)):
                continue
            for pin in self.wires[i]:
                for src, v in pin.items():
                    if src not in allowed and (self.mode != "open" or src in self.inputs):
                        self.add(-enable, -v)
        return enable


CONTROLS = ("free", "pairwise", "ordered", "dense")
VARIANTS = ("portfolio", "compact", "open")
MODES = (*CONTROLS, "roots", "arity", "allow", "include", "groups", *VARIANTS)


def search(logic, bounds, args, mode, seed):
    inputs, outputs, mask, _ = logic
    t0 = time.monotonic()
    phases = []
    if mode not in CONTROLS and len(inputs) <= 8:
        factors = Factors(inputs, outputs, mask)
        if factors.build():
            for name, roots in factors.variants():
                if mode not in VARIANTS and name != "base":
                    continue
                proposal = wiring(roots, name == "copy")
                if proposal and len(proposal[0]) <= bounds["slots"] and (name, proposal) not in phases:
                    phases.append((name, proposal))
    # Vary only the SAT input ordering, keeping the decomposition and truth rows fixed.
    if seed:
        order = list(inputs)
        random.Random(seed).shuffle(order)
        inputs = {p: inputs[p] for p in order}
    # Omit Pyrope operand lists even from dormant clauses.
    candidates = {}
    with Solver(name=args.solver) as solver:
        w = Experiment(
            solver, (inputs, outputs, mask, {}), bounds["slots"], bounds["sites"], bounds["depth"], bounds["fanout"], 8, mode=mode
        )
        if bounds["input_cap"]:
            for src in inputs:
                w.limit([pin[src] for wires in w.wires for pin in wires], bounds["input_cap"])
        if mode == "ordered":
            for prev, cur in zip(w.levels, w.levels[1:]):
                for a, b in zip(prev[1:-1], cur[1:-1]):
                    w.add(-cur[0], -a, b)
        guards = [(name, w.group(*template)) for name, template in phases]
        initial = (
            range(mask.bit_length())
            if mode == "dense"
            else sorted({0, mask.bit_length() - 1, *(1 << k for k in range(len(inputs)))})
        )
        for row in initial:
            w.pattern(row)
        setup = time.monotonic() - t0
        clauses = solver.nof_clauses()
        first = None
        first_conflicts = None
        # Give each grouping a turn. Always retain an unrestricted fallback
        # on failure. A limited search is never a proof of infeasibility.
        attempts = [(name, [guard]) for name, guard in guards] + [("free", [])]
        for index, (name, assumptions) in enumerate(attempts):
            remaining = args.seconds - (time.monotonic() - t0)
            if remaining <= 0 or (name == "free" and candidates):
                break
            budget = remaining / (len(attempts) - index)
            if len(guards) == 1 and name != "free":
                budget = 0.9 * remaining
            for gates, drivers, phase in w.search(args.models, budget, [(name, assumptions)]):
                elapsed = time.monotonic() - t0
                if elapsed > args.seconds:
                    break
                if first is None:
                    first = elapsed
                    first_conflicts = solver.accum_stats()["conflicts"]
                candidates.setdefault(identity(gates, drivers), (gates, drivers, phase, elapsed))
                if len(candidates) >= args.models:
                    break
            if len(candidates) >= args.models:
                break
        sat_s = time.monotonic() - t0
        stats = {
            "mode": mode,
            "seed": seed,
            "templates": len(guards),
            "setup_s": setup,
            "initial_clauses": clauses,
            "first_s": first,
            "first_conflicts": first_conflicts,
            "search_s": sat_s,
            "rows": len(w.rows),
            "conflicts": solver.accum_stats()["conflicts"],
            "status": "sat" if candidates else "unsat" if getattr(w, "status", None) == "unsat" else "timeout",
        }
    return stats, list(candidates.values())


def run_case(task):
    prp, args = task
    root = args.out / prp.stem
    root.mkdir()
    logic = read_logic(prp)
    ref = measure(root, "ref", prp.with_suffix(".v"), prp)
    prove(root, "ref", prp.with_suffix(".v"), prp)
    if args.blind:
        bounds = {"slots": 16, "sites": 16 * max(COST.values()), "depth": 16, "fanout": 0, "input_cap": 0}
    else:
        levels, fo, pi, _ = reference_bounds(prp.with_suffix(".v"), logic[0], logic[1], ref["cells"], None)
        bounds = {
            "slots": ref["cells"],
            "sites": round(ref["area"] / SITE),
            "depth": max(levels.values()),
            "fanout": fo,
            "input_cap": pi,
        }
    results = []
    for seed in range(args.repeats):
        for mode in args.modes:
            start = time.monotonic()
            stats, batch = search(logic, bounds, args, mode, seed)
            metrics = []
            for i, (gates, drivers, phase, when) in enumerate(batch):
                values = simulate(gates, logic[0], logic[2])
                if any(values[drivers[p]] != bits for p, bits in logic[1].items()):
                    raise ValueError("simulation mismatch")
                cell_fo, input_fo = fanouts(logic[0], gates, drivers)
                sites = sum(COST[c] for c, _, _ in gates)
                depth = max(depths(logic[0], gates, drivers).values())
                if (
                    depth > bounds["depth"]
                    or sites > bounds["sites"]
                    or len(gates) > bounds["slots"]
                    or (bounds["fanout"] and cell_fo > bounds["fanout"])
                    or (bounds["input_cap"] and input_fo > bounds["input_cap"])
                ):
                    raise ValueError("structural bounds violated")
                label = f"{mode}_{seed}_{i}"
                path = root / f"{label}.v"
                path.write_text(verilog(logic[0], gates, drivers))
                m = measure(root, label, path, prp)
                if m["cells"] != len(gates) or round(m["area"] / SITE) != sites:
                    raise ValueError("mapped structure changed")
                m.update(phase=phase, found_s=when, depth=depth, fanout=cell_fo, input_fo=input_fo)
                metrics.append(m)
            row = dict(case=prp.stem, **bounds, **stats, ref_ps=ref["delay_ps"], timed=len(metrics))
            if metrics:
                best = min(metrics, key=lambda m: (m["delay_ps"], m["area"]))
                row.update(
                    first_ps=metrics[0]["delay_ps"],
                    fast_ps=best["delay_ps"],
                    winner=best["label"],
                    phase=best["phase"],
                    winner_found_s=best["found_s"],
                    area=best["area"],
                    adp2_ratio=best["adp2"] / ref["adp2"],
                    lec=prove(root, best["label"], root / (best["label"] + ".v"), prp),
                )
            row["wall_s"] = time.monotonic() - start
            (root / f"{mode}_{seed}.json").write_text(json.dumps({"summary": row, "metrics": metrics}, indent=2))
            print(
                prp.stem[:2],
                mode,
                seed,
                stats["status"],
                round(stats["first_s"] or stats["search_s"], 3),
                len(metrics),
                row.get("fast_ps"),
                flush=True,
            )
            results.append(row)
    return results


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("cases", nargs="*", default=["14", "34"])
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--blind", action="store_true", help="use 16 slots and no reference-derived bounds")
    p.add_argument("--modes", nargs="+", choices=MODES, default=["free", "groups", "portfolio"])
    p.add_argument("--seconds", type=float, default=5)
    p.add_argument("--models", type=int, default=16)
    p.add_argument("--repeats", type=int, default=1)
    p.add_argument("--solver", choices=["g4", "m22", "mcb"], default="g4")
    args = p.parse_args()
    cases = {p.stem[:2]: p for p in Path(__file__).with_name("revmap").glob("*.prp")}
    if set(args.cases) - cases.keys() or min(args.seconds, args.models, args.repeats) <= 0:
        p.error("expected two-digit case numbers and positive budgets")
    args.modes = list(dict.fromkeys(args.modes))
    args.out = args.out.resolve()
    args.out.mkdir(parents=True)
    hashes = {}
    for path in (
        Path(LHD),
        Path(LIB),
        Path(__file__),
        Path(__file__).with_name("revmap_sat.py"),
        Path(__file__).with_name("revmap_search.py"),
    ):
        with path.open("rb") as stream:
            hashes[path.name] = hashlib.file_digest(stream, "sha256").hexdigest()
    (args.out / "run.json").write_text(json.dumps(dict(vars(args), lhd=LHD, liberty=LIB, sha256=hashes), default=str, indent=2))
    lhd(args.out, "gensim", "pass", "liberty", "gensim", LIB, "--emit-dir", f"lg:{args.out}/cells")
    with ProcessPoolExecutor() as pool:
        rows = [r for group in pool.map(run_case, [(cases[n], args) for n in dict.fromkeys(args.cases)]) for r in group]
    with (args.out / "summary.csv").open("w") as f:
        writer = csv.DictWriter(f, fieldnames=list(max(rows, key=len)))
        writer.writeheader()
        writer.writerows(rows)


if __name__ == "__main__":
    main()
