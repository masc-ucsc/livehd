# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# /// script
# requires-python = ">=3.11"
# dependencies = ["python-sat==1.9.dev27"]
# ///
"""Whole-window SAT experiment for the scalar revmap fixtures. See README.md."""

import argparse
import ast
import csv
import hashlib
import json
import math
import os
import re
import subprocess
import time
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
from threading import Timer

from pysat.card import CardEnc
from pysat.formula import IDPool
from pysat.solvers import Solver
from revmap_search import CELLS, LHD, LIB

# All lhdfake2n base areas are integral multiples of the tie-cell area.
SITE = math.gcd(*(round(c["area"] * 1e6) for c in CELLS.values())) / 1e6
COST = {name: round(c["area"] / SITE) for name, c in CELLS.items()}


def expression(text):
    """Translate the fixture/Liberty Boolean subset to hashable expression trees."""

    def visit(node):
        if isinstance(node, ast.Name):
            return node.id
        if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Invert):
            return ("~", visit(node.operand))
        if isinstance(node, ast.BinOp):
            op = {ast.BitAnd: "&", ast.BitOr: "|", ast.BitXor: "^"}[type(node.op)]
            return op, visit(node.left), visit(node.right)
        raise ValueError(text)

    return visit(ast.parse(text.replace("!", "~"), mode="eval").body)


def evaluate(expr, values, mask):
    if isinstance(expr, str):
        return values[expr]
    op, *args = expr
    a = evaluate(args[0], values, mask)
    if op == "~":
        return mask ^ a
    b = evaluate(args[1], values, mask)
    return {"&": a & b, "|": a | b, "^": a ^ b}[op]


FUNCTIONS = {name: [expression(fn) for fn in c["outs"].values()] for name, c in CELLS.items()}


def dependencies(cell, output):
    # A multi-output cell may have independent input cones.
    expr = list(CELLS[cell]["outs"].values())[output]
    return [i for i, pin in enumerate(CELLS[cell]["ins"]) if pin in re.findall(r"\w+", expr)]


def on_path(gates, drivers, target, start, endpoint):
    upstream = {start}
    reached = set()
    for cell, pins, nets in gates:
        for j, net in enumerate(nets):
            sources = {pins[k] for k in dependencies(cell, j)}
            if sources & upstream:
                upstream.add(net)
            if (cell == target and (not start or net in upstream)) or sources & reached:
                reached.add(net)
    return drivers[endpoint] in reached if endpoint else bool(reached)


def read_logic(path):
    source = re.sub(r"/\*.*?\*/", "", path.read_text(), flags=re.DOTALL)
    ins, outs, body = re.fullmatch(r"\s*comb top\((.*?)\)\s*->\s*\((.*?)\)\s*\{(.*)\}\s*", source, re.DOTALL).groups()
    inputs, outputs = (re.findall(r"(\w+):U1", ports) for ports in (ins, outs))
    rows = 1 << len(inputs)
    mask = (1 << rows) - 1
    values = {name: sum(1 << k for k in range(rows) if k >> i & 1) for i, name in enumerate(inputs)}
    hints = {}
    for line in body.strip().splitlines():
        name, rhs = re.fullmatch(r"(?:const )?(\w+)(?::U1)?\s*=\s*(.*)", line.strip()).groups()
        values[name] = evaluate(expression(rhs), values, mask)
        hints[name] = list(dict.fromkeys(re.findall(r"\w+", rhs)))
    return {p: values[p] for p in inputs}, {p: values[p] for p in outputs}, mask, hints


def depths(inputs, gates, drivers):
    """Count mapped cells, including inverters and buffers, on each longest path."""
    values = dict.fromkeys(inputs, 0)
    for _, sources, nets in gates:
        level = 1 + max(values[src] for src in sources)
        values.update(dict.fromkeys(nets, level))
    return {p: values[src] for p, src in drivers.items()}


def fanouts(inputs, gates, drivers):
    counts = Counter(drivers.values())
    for _, sources, _ in gates:
        counts.update(sources)
    return max(n for src, n in counts.items() if src not in inputs), max(counts[p] for p in inputs)


def family(cell):
    # In the synthetic library, polarity variants differ by a top-level inversion.
    return tuple(fn[1] if fn[0] == "~" else fn for fn in FUNCTIONS[cell])


def profile(inputs, gates, mode):
    """Per-level multiset. A cone is structural reachability, even through redundant pins."""
    levels = dict.fromkeys(inputs, 0)
    cones = {p: (p,) for p in inputs}
    result = []
    for cell, sources, nets in gates:
        level = 1 + max(levels[p] for p in sources)
        cone = tuple(sorted(set().union(*(cones[p] for p in sources))))
        levels.update(dict.fromkeys(nets, level))
        cones.update(dict.fromkeys(nets, cone))
        choices = (cell,) if "cells" in mode else ()
        if "family" in mode:
            choices = tuple(c for c in CELLS if family(c) == family(cell))
        result.append((level, len(sources) if "arity" in mode else 0, choices, cone if "cones" in mode else ()))
    return sorted(result)


def reference_bounds(path, inputs, outputs, cells, mode):
    # The fixtures are topologically ordered named-pin structural Verilog.
    # Only structural bounds escape this function.
    text = path.read_text()
    gates = []
    for name, body in re.findall(r"^(\w+) \w+\((.*?)\);", text, re.MULTILINE | re.DOTALL):
        if name == "module":
            continue
        pins = dict(re.findall(r"\.(\w+)\((\w+)\)", body))
        gates.append((name, [pins[k] for k in CELLS[name]["ins"]], [pins[k] for k in CELLS[name]["outs"] if k in pins]))
    drivers = dict(re.findall(r"assign (\w+) = (\w+);", text))
    if len(gates) != cells or drivers.keys() != outputs.keys():
        raise ValueError(f"unexpected reference syntax: {path}")
    return depths(inputs, gates, drivers), *fanouts(inputs, gates, drivers), profile(inputs, gates, mode) if mode else []


def simulate(gates, inputs, mask):
    values = inputs.copy()
    for cell, sources, nets in gates:
        pins = dict(zip(CELLS[cell]["ins"], (values[src] for src in sources), strict=True))
        for net, fn in zip(nets, FUNCTIONS[cell], strict=True):
            values[net] = evaluate(fn, pins, mask)
    return values


def verilog(inputs, gates, drivers):
    ports = [f"input {p}" for p in inputs] + [f"output {p}" for p in drivers]
    lines = [f"module top({', '.join(ports)});"]
    for i, (cell, sources, nets) in enumerate(gates):
        pins = CELLS[cell]["ins"] + list(CELLS[cell]["outs"])
        binds = [f".{p}({n})" for p, n in zip(pins, sources + nets, strict=True)]
        lines.extend([f"wire {', '.join(nets)};", f"{cell} g{i}({', '.join(binds)});"])
    lines.extend(f"assign {p} = {net};" for p, net in drivers.items())
    return "\n".join([*lines, "endmodule", ""])


class Window:
    """One incremental CNF. A signal is a primary input or a specific slot output."""

    def __init__(self, solver, logic, slots, area, depth, fanout, pins):
        self.sat = solver
        self.pool = IDPool()
        self.inputs, self.outputs, self.mask, hints = logic
        self.depth = depth
        self.levels = []
        self.simple = self.var()
        self.single = self.var()
        self.rows = set()
        self.cells = []
        self.wires = []
        self.nets = []
        self.active = []
        self.true = self.var()
        self.add(self.true)
        allowed = [c for c, spec in CELLS.items() if len(spec["ins"]) <= pins and COST[c] <= area]
        loads = {}
        levels = {}
        # Unary prefix sums. Only lower implications are needed for an upper bound.
        previous = [self.true]
        for i in range(slots):
            active = self.var()
            if i:
                self.add(-active, self.active[-1])
            self.active.append(active)
            cells = self.choice(allowed, [active])
            self.cells.append(cells)
            totals = [self.true] + [self.var() for _ in range(area)] + [-self.true]
            for cost in {COST[c] for c in cells}:
                paid = self.var()
                for c, gate in cells.items():
                    if COST[c] == cost:
                        self.add(-gate, paid)
                for j, prev in enumerate(previous[: area + 1]):
                    self.add(-paid, -prev, totals[min(j + cost, area + 1)])
            previous = totals

            # level[k] means depth >= k+1. Edges go only to earlier slots.
            level = [active] + [self.var() for _ in range(depth - 1)] + [-self.true]
            self.levels.append(level)
            wires = []
            for pin in range(pins):
                enabled = [gate for c, gate in cells.items() if len(CELLS[c]["ins"]) > pin]
                select = self.choice([*self.inputs, *loads], enabled)
                for earlier in wires:
                    for src, use in select.items():
                        self.add(-self.simple, -use, -earlier[src])
                wires.append(select)
                for src, consumers in loads.items():
                    use = select[src]
                    consumers.append(use)
                    for k in range(depth):
                        self.add(-use, -levels[src][k], level[k + 1])
            self.wires.append(wires)
            # Canonical order for interchangeable inputs. NAND2 has asymmetric arcs.
            for pin in range(1, pins):
                symmetric = [
                    g
                    for c, g in cells.items()
                    if c != "NAND2" and re.fullmatch(r"X?N?(AND|OR)\d+|XOR\d+|HA|FA|BOTH", c) and len(CELLS[c]["ins"]) > pin
                ]
                ordered = self.var()
                for gate in symmetric:
                    self.add(-gate, ordered)
                left = list(wires[pin - 1].values())
                for k, right in enumerate(wires[pin].values()):
                    self.add(-ordered, -right, *left[: k + 1])
            nets = [f"w{i}_{j}" for j in range(2)]
            self.nets.append(nets)
            for net in nets:
                loads[net] = []
                levels[net] = level
        self.drivers = {port: self.choice(loads, [self.true]) for port in self.outputs}
        for select in self.drivers.values():
            for net, use in select.items():
                loads[net].append(use)
        for active, cells, (a, b) in zip(self.active, self.cells, self.nets):
            self.add(-active, *loads[a], *loads[b])
            for c, gate in cells.items():
                if len(FUNCTIONS[c]) == 2:
                    self.add(-self.simple, -gate, *loads[a])
                    self.add(-self.simple, -gate, *loads[b])
            for net, valid in [(a, [active]), (b, [g for c, g in cells.items() if len(FUNCTIONS[c]) == 2])]:
                for use in loads[net]:
                    self.add(-use, *valid)
                for clause in CardEnc.atmost(loads[net], bound=1, vpool=self.pool).clauses:
                    self.add(-self.single, *clause)
                if fanout:
                    self.limit(loads[net], fanout)

        self.hints = hints
        self.seed = self.source_wiring(hints)

    def path_marks(self, target, start, upstream):
        # An existential witness per net. A marked output either starts at
        # the requested cell or follows a selected pin carrying a mark.
        reached = {start: self.true} if start else {}
        for cells, wires, nets in zip(self.cells, self.wires, self.nets):
            through = []
            for pin in wires:
                via = self.var()
                self.add(-via, *(pin[src] for src in reached))
                for src, mark in reached.items():
                    self.add(-via, -pin[src], mark)
                through.append(via)
            for j, net in enumerate(nets):
                mark = reached[net] = self.var()
                for c, gate in cells.items():
                    if c == target:
                        if upstream:
                            self.add(-mark, -gate, upstream[net])
                    elif j < len(FUNCTIONS[c]):
                        self.add(-mark, -gate, *(through[k] for k in dependencies(c, j)))
        return reached

    def require(self, target, start, endpoint):
        self.add(*(cells[target] for cells in self.cells if target in cells))
        if endpoint:
            upstream = self.path_marks(None, start, None) if start else None
            reached = self.path_marks(target, None, upstream)
            for net, use in self.drivers[endpoint].items():
                self.add(-use, reached[net])

    def constrain_profile(self, entries):
        # Assign slots by level. A gate must use at least one predecessor on
        # the immediately preceding level. Cell-to-cell edges remain unknown.
        info = {p: (0, {p}) for p in self.inputs}
        for i, (level, arity, choices, cone) in enumerate(entries):
            self.add(
                *(
                    v
                    for c, v in self.cells[i].items()
                    if (not arity or len(CELLS[c]["ins"]) == arity) and (not choices or c in choices)
                )
            )
            selectors = [(info[src], use) for pin in self.wires[i] for src, use in pin.items()]
            self.add(*(use for (prev, _), use in selectors if prev == level - 1))
            for (prev, upstream), use in selectors:
                if prev >= level or (cone and not upstream.issubset(cone)):
                    self.add(-use)
            for p in cone:
                self.add(*(use for (_, upstream), use in selectors if p in upstream))
            for net in self.nets[i]:
                info[net] = (level, set(cone))

    def exact_depth(self):
        # A lower bound also needs the reverse implication: each claimed
        # level must have a selected predecessor reaching the previous one.
        for i, level in enumerate(self.levels):
            edges = []
            for nets in self.nets[:i]:
                edge = self.var()
                self.add(-edge, *(pin[n] for pin in self.wires[i] for n in nets))
                edges.append(edge)
            for k in range(1, self.depth):
                witnesses = []
                for j, edge in enumerate(edges):
                    via = self.var()
                    self.add(-via, edge)
                    self.add(-via, self.levels[j][k - 1])
                    witnesses.append(via)
                self.add(-level[k], *witnesses)
        self.add(*(level[self.depth - 1] for level in self.levels))

    def source_wiring(self, hints, relaxed=False):
        # Try one slot per Pyrope local, using its named operands in any pin
        # order. Dropping this assumption frees every pin and output again.
        seed = self.var()
        nets = {p: p for p in self.inputs}
        index = 0
        for name, sources in hints.items():
            if name in self.outputs:
                if len(sources) != 1 or sources[0] not in nets or nets[sources[0]] in self.inputs:
                    return -self.true
                self.add(-seed, self.drivers[name][nets[sources[0]]])
                continue
            if index >= len(self.cells) or len(sources) > len(self.wires[index]):
                return -self.true
            allowed = [gate for c, gate in self.cells[index].items() if len(CELLS[c]["ins"]) == len(sources)]
            self.add(-seed, *allowed)
            for src in sources:
                if not relaxed or src in self.inputs:
                    self.add(-seed, *(pin[nets[src]] for pin in self.wires[index]))
            nets[name] = self.nets[index][0]
            index += 1
        return seed

    def var(self):
        return self.pool.id()

    def add(self, *lits):
        self.sat.add_clause(list(lits))

    def limit(self, lits, bound):
        if len(lits) > bound:
            self.sat.append_formula(CardEnc.atmost(lits, bound=bound, vpool=self.pool).clauses)

    def choice(self, options, enabled):
        select = {key: self.var() for key in options}
        self.limit(list(select.values()), 1)
        for on in enabled:
            self.add(-on, *select.values())
        for use in select.values():
            self.add(-use, *enabled)
        return select

    def connect(self, select, dest, src):
        self.add(-select, -dest, src)
        self.add(-select, dest, -src)

    def encode(self, expr, pins, cache):
        if isinstance(expr, str):
            return pins[expr]
        op, *args = expr
        a = self.encode(args[0], pins, cache)
        if op == "~":
            return -a
        b = self.encode(args[1], pins, cache)
        if (op, a, b) in cache:
            return cache[op, a, b]
        z = cache[op, a, b] = self.var()
        if op == "^":
            for x, y in [(a, b), (-a, -b), (-a, b), (a, -b)]:
                self.add(x, y, -z if (x == a) == (y == b) else z)
        else:
            x, y, out = (a, b, z) if op == "&" else (-a, -b, -z)
            self.add(-x, -y, out)
            self.add(x, -out)
            self.add(y, -out)
        return z

    def pattern(self, row):
        self.rows.add(row)
        values = {p: self.true if bits >> row & 1 else -self.true for p, bits in self.inputs.items()}
        for cells, wires, nets in zip(self.cells, self.wires, self.nets):
            pins = [self.var() for _ in wires]
            for pin, select in zip(pins, wires):
                for src, use in select.items():
                    self.connect(use, pin, values[src])
            values.update({net: self.var() for net in nets})
            cache = {}
            for cell, gate in cells.items():
                binding = dict(zip(CELLS[cell]["ins"], pins))
                for net, fn in zip(nets, FUNCTIONS[cell]):
                    self.connect(gate, values[net], self.encode(fn, binding, cache))
        for port, select in self.drivers.items():
            for src, use in select.items():
                self.add(-use, values[src] if self.outputs[port] >> row & 1 else -values[src])

    def decode(self):
        model = set(self.sat.get_model())
        chosen = []

        def pick(select):
            for option, var in select.items():
                if var in model:
                    chosen.append(var)
                    return option
            raise RuntimeError("missing choice")

        gates = []
        for active, cells, wires, nets in zip(self.active, self.cells, self.wires, self.nets):
            if active not in model:
                break
            cell = pick(cells)
            sources = [pick(w) for w in wires[: len(CELLS[cell]["ins"])]]
            gates.append((cell, sources, nets[: len(FUNCTIONS[cell])]))
        drivers = {p: pick(select) for p, select in self.drivers.items()}
        return gates, drivers, chosen

    def repairs(self, gates, drivers, path):
        # Reopen one gate along the measured worst path. If space permits,
        # insert a slot before it for decomposition, buffering or replication.
        indices = list(dict.fromkeys(int(m[1]) for arc in reversed(path) if (m := re.match(r"g(\d+):", arc["pin"]))))
        for i in indices:
            for extra in range(int(len(gates) < len(self.cells)), -1, -1):
                keep = []
                rename = {p: p for p in self.inputs}
                for k, (cell, sources, nets) in enumerate(gates):
                    j = k + (extra if k >= i else 0)
                    if k != i:
                        keep.append(self.cells[j][cell])
                        keep.extend(pin[rename[src]] for pin, src in zip(self.wires[j], sources))
                    rename.update(zip(nets, self.nets[j]))
                for port, src in drivers.items():
                    if extra and src in gates[i][2]:
                        # A port may move to the new gate while the old one drives internal loads.
                        keep.extend(-v for net, v in self.drivers[port].items() if net not in self.nets[i] + self.nets[i + 1])
                    else:
                        keep.append(self.drivers[port][rename[src]])
                size = len(gates) + extra
                keep.append(self.active[size - 1])
                if size < len(self.cells):
                    keep.append(-self.active[size])
                if extra:
                    for port, src in drivers.items():
                        if src not in gates[i][2] or not any(src in pins for _, pins, _ in gates):
                            continue
                        # Isolate external load from the copy on the internal path.
                        separate = [self.drivers[port][self.nets[i][0]]]
                        separate.extend(-pin[net] for pin in self.wires[i + 1] for net in self.nets[i])
                        yield "split", [*keep, *separate, self.simple]
                    # Try a unary stage on this net.
                    unary = [-v for c, v in self.cells[i + 1].items() if len(CELLS[c]["ins"]) > 1]
                    yield "drive", [*keep, *unary]
                yield "remap", [*keep, self.simple]

    def candidates(self, count, seconds, plain):
        # Start at the two poles and all one-hot vectors. Refine with complete
        # bit-parallel simulation, including every side output, before timing.
        for row in sorted({0, self.mask.bit_length() - 1, *(1 << i for i in range(len(self.inputs)))}):
            self.pattern(row)
        phases = []
        if not plain:
            shallow = [-level[2] for level in self.levels] if self.depth > 2 else []
            phases = [
                ("source", [self.seed]),
                ("replicate", [self.simple, self.single, *shallow]),
                ("shallow", [self.simple, *shallow]),
                ("simple", [self.simple]),
            ]
        phases.append(("free", []))
        yield from self.search(count, seconds, phases)

    def search(self, count, seconds, phases):
        start = time.monotonic()
        found = 0
        for index, (phase, assumptions) in enumerate(phases, 1):
            if phase == "replicate" and not found and self.seed != -self.true:
                # A source local can exceed the fanout or depth cap. Keep
                # primary operands but let SAT replace intermediate operands.
                phase, assumptions = "relaxed", [self.source_wiring(self.hints, relaxed=True)]
            budget = seconds * index / len(phases) - (time.monotonic() - start)
            if budget <= 0:
                continue
            timer = Timer(budget, self.sat.interrupt)
            timer.start()
            try:
                while found < math.ceil(count * index / len(phases)) and timer.is_alive():
                    result = self.sat.solve_limited(assumptions=assumptions, expect_interrupt=True)
                    if result is None:
                        break
                    if not result:
                        if not assumptions:
                            self.status = "exhausted" if found else "unsat"
                            return
                        break
                    gates, drivers, chosen = self.decode()
                    values = simulate(gates, self.inputs, self.mask)
                    failures = {values[drivers[p]] ^ truth for p, truth in self.outputs.items()} - {0}
                    if failures:
                        for row in sorted({(bits & -bits).bit_length() - 1 for bits in failures}):
                            if row in self.rows:
                                raise RuntimeError("SAT and simulation disagree")
                            self.pattern(row)
                        continue
                    self.add(*(-v for v in chosen))
                    yield gates, drivers, phase
                    found += 1
                    if found == count:
                        self.status = "limit"
                        return
            finally:
                timer.cancel()
                timer.join()
                self.sat.clear_interrupt()
        self.status = "timeout" if not phases[-1][1] else "partial"


def identity(gates, drivers):
    """Number cells on first use from the ports so slot permutations count once."""
    source = {net: (i, j) for i, (_, _, nets) in enumerate(gates) for j, net in enumerate(nets)}
    seen = {}

    def walk(net):
        if net not in source:
            return net
        i, j = source[net]
        if i in seen:
            return seen[i], j
        seen[i] = len(seen)
        cell, pins, _ = gates[i]
        return cell, j, tuple(map(walk, pins))

    return tuple(map(walk, drivers.values()))


def lhd(root, label, *args):
    result = root / f"{label}.json"
    cmd = [LHD, *args, "--workdir", root / label, "--result-json", result, "-q"]
    proc = subprocess.run(cmd, check=False, capture_output=True, text=True, timeout=60)
    if proc.returncode:
        raise RuntimeError(f"{result}: {proc.stderr[-1000:]}")
    return json.loads(result.read_text())


def measure(root, label, path, prp):
    start = time.monotonic()
    if path == prp:
        opts = ["--set", "synth.mapper=bsyn", "--emit", f"verilog:{root}/bsyn.v"]
    else:
        opts = ["--set", "compile.slang.liberty_cells=true", "--set", "synth.input_mapped=true"]
    result = lhd(
        root,
        label,
        "synth",
        path,
        "--top",
        "top",
        "--set",
        f"synth.liberty={LIB}",
        "--set",
        f"synth.sdc={prp.with_suffix('.sdc')}",
        *opts,
    )
    (design,) = result["qor"]["sta"]["designs"]
    (period,) = design["setup_summary"]["clock_periods_ps"].values()
    delay = period - 1000 * design["wns"]
    if not (design["constraints_complete"] and design["timing_cells_complete"] and delay > 0 and design["area"] > 0):
        raise ValueError(f"incomplete timing: {root}/{label}.json")
    return {
        "label": label,
        "cells": design["cells"],
        "area": design["area"],
        "delay_ps": delay,
        "adp2": design["area"] * (delay / 1000) ** 2,
        "seconds": time.monotonic() - start,
    }


def prove(root, label, source, prp):
    result = lhd(
        root,
        f"lec_{label}",
        "lec",
        "--impl",
        f"verilog:{source}",
        "--ref",
        prp,
        "--top",
        "top",
        "--lib",
        f"lg:{root.parent}/cells",
        "--set",
        "formal.effort=proof",
    )
    verdict = result["lec"]["verdict"]
    if verdict != "proven-full":
        raise ValueError(f"{root}/{label}: {verdict}")
    return verdict


def experiment(prp, args):
    start = time.monotonic()
    root = args.out / prp.stem
    root.mkdir()
    reference = prp.with_suffix(".v")
    ref = measure(root, "ref", reference, prp)
    ref["lec"] = prove(root, "ref", reference, prp)
    bsyn = measure(root, "bsyn", prp, prp)
    bsyn["lec"] = prove(root, "bsyn", root / "bsyn.v", prp)
    logic = read_logic(prp)
    slots = args.slots or ref["cells"]
    area = args.sites or round(ref["area"] / SITE)
    ref_levels, gate_max, input_max, entries = reference_bounds(reference, logic[0], logic[1], ref["cells"], args.profile)
    ref.update(depth=max(ref_levels.values()), fanout=gate_max, input_fanout=input_max)
    fanout = {"ref": gate_max, "all": max(gate_max, input_max)}.get(args.fanout, args.fanout)
    pi_cap = {"ref": input_max, "all": fanout}.get(args.fanout, 0)
    depth = ref["depth"] if args.depth in ("ref", "ports", "exact") else args.depth or slots
    bounds = ref_levels if args.depth == "ports" else dict.fromkeys(ref_levels, depth)
    requirements = []
    for hint in args.require:
        cell, _, port = hint.partition("@")
        launch = ""
        if port in ("worst", "path"):
            sta = json.loads((root / "bsyn.json").read_text())["qor"]["sta"]["designs"][0]
            worst = sta["setup_summary"]["worst_setup"]
            if port == "path":
                launch = worst["path"][0]["pin"]
            port = worst["endpoint"]
        elif ":" in port:
            launch, port = port.split(":", 1)
        if launch and launch not in logic[0]:
            raise ValueError(f"{prp}: unknown input {launch}")
        if port and port not in logic[1]:
            raise ValueError(f"{prp}: unknown output {port}")
        requirements.append((cell, launch, port))
    results = []
    seen = set()
    designs = []

    def score(batch):
        for gates, drivers, phase in batch:
            key = identity(gates, drivers)
            if key in seen:
                continue
            if not all(on_path(gates, drivers, *hint) for hint in requirements):
                raise ValueError(f"{prp}: required cell missing from path")
            seen.add(key)
            designs.append((gates, drivers))
            i = len(results)
            label = f"sat{i:03}"
            path = root / f"{label}.v"
            path.write_text(verilog(logic[0], gates, drivers))
            metric = measure(root, label, path, prp)
            if (
                metric["cells"] != len(gates)
                or round(metric["area"] / SITE) != sum(COST[c] for c, _, _ in gates)
                or round(metric["area"] / SITE) > area
            ):
                raise ValueError(f"{path}: mapped structure changed")
            levels = depths(logic[0], gates, drivers)
            if any(levels[p] > bounds[p] for p in levels) or (args.depth == "exact" and max(levels.values()) != depth):
                raise ValueError(f"{path}: depth bound violated")
            if args.distinct and any(len(set(pins)) != len(pins) for _, pins, _ in gates):
                raise ValueError(f"{path}: repeated pin source")
            if entries and profile(logic[0], gates, args.profile) != entries:
                raise ValueError(f"{path}: profile violated")
            gate_fo, pi_fo = fanouts(logic[0], gates, drivers)
            if (fanout and gate_fo > fanout) or (pi_cap and pi_fo > pi_cap):
                raise ValueError(f"{path}: fanout bound violated")
            metric.update(depth=max(levels.values()), fanout=gate_fo, input_fanout=pi_fo)
            metric["phase"] = phase
            results.append(metric)

    t0 = time.monotonic()
    with Solver(name="g4") as solver:
        window = Window(solver, logic, slots, area, depth, fanout, args.pins)
        if pi_cap:
            for src in logic[0]:
                window.limit([pin[src] for wires in window.wires for pin in wires], pi_cap)
        if args.depth == "exact":
            window.exact_depth()
        if args.depth == "ports":
            for port, cap in bounds.items():
                for level, nets in zip(window.levels, window.nets):
                    for net in nets:
                        window.add(-window.drivers[port][net], -level[cap])
        if entries:
            window.constrain_profile(entries)
        if args.distinct:
            for wires in window.wires:
                for i, pin in enumerate(wires):
                    for other in wires[:i]:
                        for src, v in pin.items():
                            window.add(-v, -other[src])
        for hint in requirements:
            window.require(*hint)
        batch = list(window.candidates(args.models, args.seconds, args.plain))
        status = window.status
        rounds = 0
        sat_s = time.monotonic() - t0
        score(batch)
        initial = len(results)
        for _ in range(args.refine):
            if not results or status == "exhausted":
                break
            index = min(range(len(results)), key=lambda k: (results[k]["delay_ps"], results[k]["area"]))
            incumbent = results[index]
            if incumbent["delay_ps"] <= ref["delay_ps"] * (1 + 1e-6):
                break
            sta = json.loads((root / (incumbent["label"] + ".json")).read_text())["qor"]["sta"]["designs"][0]
            phases = list(window.repairs(*designs[index], sta["setup_summary"]["worst_setup"]["path"]))
            if not phases:
                break
            rounds += 1
            t0 = time.monotonic()
            batch = list(window.search(args.models, args.seconds, phases))
            sat_s += time.monotonic() - t0
            score(batch)
            if min(m["delay_ps"] for m in results) >= incumbent["delay_ps"]:
                break
        stats = {
            "status": "sat" if results else status,
            "initial_stop": status,
            "refinements": rounds,
            "sat_s": sat_s,
            "patterns": len(window.rows),
            "initial": initial,
            "variables": solver.nof_vars(),
            "clauses": solver.nof_clauses(),
            "slots": slots,
            "sites": area,
            "depth": depth,
            "fanout": fanout,
            "input_cap": pi_cap,
            "required": " ".join(f"{c}@{i}:{p}" if i else f"{c}@{p}" if p else c for c, i, p in requirements),
        }
    row = dict(
        case=prp.stem, **stats, timed=len(results), initial_delay_ps=min((r["delay_ps"] for r in results[:initial]), default=None)
    )
    winners = {"ref": ref, "bsyn": bsyn}
    if results:
        winners["fast"] = min(results, key=lambda m: (m["delay_ps"], m["area"]))
        winners["best"] = min(results, key=lambda m: (m["adp2"], m["delay_ps"]))
    for tag, metric in winners.items():
        label = metric["label"]
        if "lec" not in metric:
            metric["lec"] = prove(root, label, root / f"{label}.v", prp)
        row.update({f"{tag}_{key}": value for key, value in metric.items()})
        row[f"{tag}_delay_ratio"] = metric["delay_ps"] / ref["delay_ps"]
        row[f"{tag}_adp2_ratio"] = metric["adp2"] / ref["adp2"]
    row["wall_s"] = time.monotonic() - start
    (root / "summary.json").write_text(
        json.dumps({"summary": row, "candidates": results, "reference_levels": ref_levels}, indent=2)
    )
    delay_text = f"{row['fast_delay_ps']:.3f}" if results else "-"
    ratio_text = f"{row['best_adp2_ratio']:.4f}" if results else "-"
    print(
        f"{prp.stem[:2]} {stats['status']:10} {len(results):3} timed  "
        f"delay ps  ref {ref['delay_ps']:.3f}  bsyn {bsyn['delay_ps']:.3f}  sat {delay_text}  "
        f"best AD² ratio {ratio_text}",
        flush=True,
    )
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cases", nargs="*", help="two-digit case numbers, default all")
    parser.add_argument("--out", type=Path, required=True, help="new run directory")
    parser.add_argument("--jobs", type=int, default=os.cpu_count())
    parser.add_argument("--models", type=int, default=48, help="maximum equivalent SAT assignments per round")
    parser.add_argument("--seconds", type=float, default=5, help="SAT search budget per round")
    parser.add_argument("--refine", type=int, default=0, help="extra search rounds around the fastest critical path")
    parser.add_argument("--plain", action="store_true", help="skip temporary search assumptions")
    parser.add_argument("--pins", type=int, default=8)
    parser.add_argument("--slots", type=int, help="default measured reference cell count")
    parser.add_argument("--sites", type=int, help="area bound in sites, default measured reference")
    parser.add_argument(
        "--depth",
        type=lambda v: v if v in ("ref", "ports", "exact") else int(v),
        help="maximum levels: N, ref (reference maximum), exact (equal maximum), ports (per-output reference), default slot count",
    )
    parser.add_argument(
        "--fanout",
        type=lambda v: v if v in ("ref", "all") else int(v),
        default=0,
        help="N per cell output (0 unlimited), ref (separate cell and input maxima), all (one reference maximum)",
    )
    parser.add_argument(
        "--profile",
        choices=["levels", "arity", "cells", "cones", "arity-cones", "cells-cones", "family", "family-cones"],
        help="diagnostic only: fix reference counts per level and optional cell properties",
    )
    parser.add_argument("--distinct", action="store_true", help="forbid connecting one signal to multiple inputs of a cell")
    parser.add_argument(
        "--require",
        action="append",
        default=[],
        metavar="CELL[@[INPUT:]OUTPUT]",
        help="require a cell anywhere or on a path (@worst uses BSYN endpoint, @path uses both ends)",
    )
    args = parser.parse_args()
    for hint in args.require:
        if hint.partition("@")[0] not in CELLS or not re.fullmatch(r"\w+(?:@(?:\w+:)?\w+)?", hint):
            parser.error(f"invalid cell requirement {hint!r}")
    if args.profile and args.slots:
        parser.error("a reference profile fixes the slot count")
    if (
        args.refine < 0
        or any(
            isinstance(v, (int, float)) and v <= 0
            for v in (args.jobs, args.models, args.seconds, args.pins, args.slots, args.sites, args.depth)
        )
        or (isinstance(args.fanout, int) and args.fanout < 0)
    ):
        parser.error("bounds must be positive, fanout can be zero")
    cases = {p.stem[:2]: p for p in sorted(Path(__file__).with_name("revmap").glob("*.prp"))}
    if set(args.cases) - cases.keys():
        parser.error(f"unknown cases: {set(args.cases) - cases.keys()}")
    paths = [p for k, p in cases.items() if not args.cases or k in args.cases]
    args.out = args.out.resolve()
    args.out.mkdir(parents=True)
    run = dict(vars(args), lhd=LHD, liberty=LIB)
    for key, path in (("lhd", LHD), ("liberty", LIB), ("script", __file__)):
        with Path(path).open("rb") as file:
            run[f"{key}_sha256"] = hashlib.file_digest(file, "sha256").hexdigest()
    (args.out / "run.json").write_text(json.dumps(run, indent=2, default=str))
    lhd(args.out, "gensim", "pass", "liberty", "gensim", LIB, "--emit-dir", f"lg:{args.out}/cells")
    with ProcessPoolExecutor(min(args.jobs, len(paths))) as pool:
        rows = list(pool.map(experiment, paths, [args] * len(paths)))
    with (args.out / "summary.csv").open("w") as f:
        writer = csv.DictWriter(f, fieldnames=list(max(rows, key=len)))
        writer.writeheader()
        writer.writerows(rows)
    for tag in ("bsyn", "fast", "best"):
        have = [r for r in rows if f"{tag}_label" in r]
        wins = sum(r[f"{tag}_delay_ratio"] < 1 - 1e-6 for r in have)
        hits = sum(r[f"{tag}_delay_ratio"] <= 1 + 1e-6 for r in have)
        passes = sum(r[f"{tag}_adp2_ratio"] <= 1.01 for r in have)
        print(f"{tag}: {len(have)}/{len(rows)} proved, {wins} faster + {hits - wins} tied, {passes} within 1% AD²")


if __name__ == "__main__":
    main()
