#!/usr/bin/env python3
"""abs_dsl.py -- the template language L: axes, their lattices, and the artefacts of a point.

A component's candidate abstractions are the points of a product of axes. Each axis is a short
chain (or lattice) of options ordered by precision; a point picks one option per axis, and the
abstraction it names is the conjunction of the options' constraints. `Axis.le(a, b)` is "option a
is at least as precise as option b". A point is at least as precise as another when it is on every
axis (`Lattice.le`); `Lattice.lower_covers` lists the points one step more precise.

A **family** turns a point (and the component's parameters, such as its channels and field
widths) into a spec in an intermediate form (`Spec`): registers, wires, Moore outputs, and per
register an ordered list of (event condition, next value). From that one form this module emits:
- the spec certificate's Verilog (`Spec.verilog`: a clocked module stepped once per event, the
  input `sel` selecting the event's channel, response words as inputs, Moore outputs), its
  channel lines for `.specfacts` and `.refmap` (`Spec.chan_lines`);
- the same step as a combinational module (`Spec.step_verilog`: the registers as inputs `<reg>`,
  their next values as outputs `nx_<reg>`), which `abs_product.py` chains once per slot to build
  the RTL x spec product the search runs on;
- a readable Lean model (`Family.lean`), and the `.refmap` skeleton (`Family.refmap_skeleton`:
  `chan`, `slot`, `req`, `group`, `init`; the `alpha` lines come from the search).

The generic family here is `buffers`: independent streams, each pushed on one channel and popped
on another, with three axes per stream:
- order: `fifo` (pops in push order) is more precise than `bag` (a pop presents any stored entry,
  picked by a response word);
- data: `unchanged` (a pop presents the pushed fields) is more precise than `free` (a pop's fields
  are response words: nothing is said about them);
- capacity: `N` (at most N entries) is more precise than `N+1`: the coarse end is the larger bound.
Its point (`fifo`, `unchanged`, N) writes, register for register, the spec of independent FIFOs
with the data unchanged (entries `<s>_<f>_<k>`, count `<s>_cnt`, a pop shifting the entries down
and writing 0 at the top, so the order of a push and a pop never matters).

Design-specific families (an interface contract, a memory relation) are Python modules that build
`Spec` objects and register a `Family` subclass; `abs_dsl.py gen --family-module <file.py>` loads
them.

    abs_dsl.py gen <point.json> <out dir> [--cert] [--family-module <file.py>]...
    abs_dsl.py covers <point.json> [--family-module ...]       (the lower covers of the point)

A point file: {"family": <name>, "name": <spec name>, "params": {...}, "point": {<axis>: <option>}}.
`gen` writes <out>/<name>.sv, <name>_step.sv, <name>.chans, <name>.specfacts (naming the certificate
lean/<name>.dcert) and <name>.lean; `--cert` writes the point's certified form (`cert_spec`: a bag of
unchanged data in slots) instead of `spec`'s.
"""
import importlib.util
import json
import math
import os
import sys

# ---------------------------------------------------------------------------------------------
# axes and lattices


class Axis:
    """A chain of options from the most precise to the coarsest (`options[0]` is the most
    precise), or, with `numeric`, the integers from `lo` up (smaller is more precise)."""

    def __init__(self, name, options=None, numeric=False, lo=0):
        self.name, self.options, self.numeric, self.lo = name, options or [], numeric, lo

    def le(self, a, b):
        if self.numeric:
            return int(a) <= int(b)
        return self.options.index(a) <= self.options.index(b)

    def finer(self, a):
        """The option one step more precise than `a` (None at the precise end)."""
        if self.numeric:
            return int(a) - 1 if int(a) - 1 >= self.lo else None
        i = self.options.index(a)
        return self.options[i - 1] if i > 0 else None

    def coarser(self, a):
        if self.numeric:
            return int(a) + 1
        i = self.options.index(a)
        return self.options[i + 1] if i + 1 < len(self.options) else None


class Lattice:
    """The product of axes: a point is a dict axis name -> option."""

    def __init__(self, axes):
        self.axes = {a.name: a for a in axes}

    def le(self, p, q):
        return all(self.axes[k].le(p[k], q[k]) for k in self.axes)

    def lower_covers(self, p):
        out = []
        for k, ax in self.axes.items():
            f = ax.finer(p[k])
            if f is not None:
                out.append((k, dict(p, **{k: f})))
        return out

    def upper_covers(self, p):
        out = []
        for k, ax in self.axes.items():
            c = ax.coarser(p[k])
            if c is not None:
                out.append((k, dict(p, **{k: c})))
        return out


# ---------------------------------------------------------------------------------------------
# the spec's intermediate form


def clog2(n):
    return max(1, math.ceil(math.log2(n))) if n > 1 else 1


def cw(n):
    """Bits to hold 0..n."""
    return max(1, math.ceil(math.log2(n + 1)))


class Spec:
    """A spec stepped once per event. Expressions are Verilog text over the inputs, registers and
    wires; `updates[reg]` is the ordered list of (condition, value): the first condition that
    holds gives the next value, none keeps the register."""

    def __init__(self, name, header=None):
        self.name = name
        self.header = header or []
        self.inputs = []     # (name, width)
        self.regs = []       # (name, width)
        self.wires = []      # (name, width, expr)
        self.outs = []       # (name, width, expr)
        self.updates = {}    # reg -> [(cond, expr)]
        self.chans = []      # dicts: name, sel, resp, obs, allow
        self.init = {}       # reg -> int or "free"

    def inp(self, n, w):
        self.inputs.append((n, w))

    def reg(self, n, w, init=0):
        self.regs.append((n, w))
        self.updates.setdefault(n, [])
        self.init[n] = init

    def wire(self, n, w, e):
        self.wires.append((n, w, e))

    def out(self, n, w, e):
        self.outs.append((n, w, e))

    def upd(self, r, cond, e):
        self.updates[r].append((cond, e))

    def chan(self, name, sel, allow, resp=(), obs=()):
        self.chans.append({"name": name, "sel": sel, "allow": allow, "resp": list(resp), "obs": list(obs)})

    @staticmethod
    def _decl(d, n, w):
        return f"  {d} {'' if w == 1 else f'[{w - 1}:0] '}{n}"

    def verilog(self):
        L = ["// TEMPORARY: to be replaced by the user's spec"] + [f"// {h}" for h in self.header]
        ports = [self._decl("input", "clk", 1)] + [self._decl("input", n, w) for n, w in self.inputs]
        ports += [self._decl("output", n, w) for n, w, _ in self.outs]
        L.append(f"module {self.name} (")
        L.append(",\n".join(ports))
        L.append(");")
        for n, w in self.regs:
            L.append(f"  reg {'' if w == 1 else f'[{w - 1}:0] '}{n};")
        for n, w, e in self.wires:
            L.append(f"  wire {'' if w == 1 else f'[{w - 1}:0] '}{n} = {e};")
        for n, w, e in self.outs:
            L.append(f"  assign {n} = {e};")
        L.append("  always @(posedge clk) begin")
        for n, _ in self.regs:
            if not self.updates[n]:
                # a register no event changes (a free start value the map gives): kept, so that it
                # stays a flop of the certificate
                L.append(f"    {n} <= {n};")
            for i, (c, e) in enumerate(self.updates[n]):
                L.append(f"    {'if' if i == 0 else 'else if'} ({c}) {n} <= {e};")
        L.append("  end")
        L.append("endmodule")
        return "\n".join(L) + "\n"

    def step_verilog(self, mod=None):
        """The step as a combinational module: registers in, next registers and outputs out."""
        mod = mod or f"{self.name}_step"
        ports = [self._decl("input", n, w) for n, w in self.inputs]
        ports += [self._decl("input", n, w) for n, w in self.regs]
        ports += [self._decl("output", f"nx_{n}", w) for n, w in self.regs]
        ports += [self._decl("output", n, w) for n, w, _ in self.outs]
        L = [f"// the step of {self.name} as a combinational module (abs_dsl.py)", f"module {mod} ("]
        L.append(",\n".join(ports))
        L.append(");")
        for n, w, e in self.wires:
            L.append(f"  wire {'' if w == 1 else f'[{w - 1}:0] '}{n} = {e};")
        for n, w, e in self.outs:
            L.append(f"  assign {n} = {e};")
        for n, _ in self.regs:
            e = n
            for c, v in reversed(self.updates[n]):
                e = f"({c}) ? ({v}) : {e}"
            L.append(f"  assign nx_{n} = {e};")
        L.append("endmodule")
        return "\n".join(L) + "\n"

    def chan_lines(self):
        out = []
        for c in self.chans:
            s = f"chan {c['name']} sel:{c['sel']}"
            if c["resp"]:
                s += " resp:" + ",".join(c["resp"])
            if c["obs"]:
                s += " obs:" + ",".join(c["obs"])
            out.append(s + f" allow:{c['allow']}")
        return out

    def product_spec(self, step_sv):
        """The spec as `abs_product.py` reads it."""
        chans = {}
        for c in self.chans:
            sel = [[k, int(v)] for k, v in (x.split("=") for x in c["sel"].split(","))]
            chans[c["name"]] = {"sel": sel, "resp": c["resp"], "obs": c["obs"], "allow": c["allow"]}
        return {"module": f"{self.name}_step", "step_sv": step_sv, "inputs": self.inputs, "regs": self.regs,
                "outputs": [[n, w] for n, w, _ in self.outs], "chans": chans}

    def specfacts(self, cert_rel):
        return "\n".join(["# TEMPORARY: to be replaced by the user's spec.",
                          f"# The spec facts of {self.name} (sym_refmap specfacts): Moore per channel, confluence per pair.",
                          f"spec {cert_rel}"] + self.chan_lines()) + "\n"


# ---------------------------------------------------------------------------------------------
# families


FAMILIES = {}


def family(cls):
    FAMILIES[cls.name] = cls
    return cls


class Family:
    name = None

    def __init__(self, params):
        self.params = params

    def lattice(self):
        raise NotImplementedError

    def spec(self, name, point):
        raise NotImplementedError

    def refmap_skeleton(self, point, slots):
        """The `.refmap` lines a point fixes, given the component's slots (from its channels)."""
        raise NotImplementedError

    def lean(self, name, point):
        return None


@family
class Buffers(Family):
    """Independent streams. params: {"streams": [{"name": s, "fields": [[f, w], ...]}],
    "depth": N (default for every stream)}. Axes, per stream s: `order_<s>`, `data_<s>`, `cap_<s>`."""
    name = "buffers"

    def streams(self):
        return self.params["streams"]

    def lattice(self):
        axes = []
        for s in self.streams():
            axes += [Axis(f"order_{s['name']}", ["fifo", "bag"]), Axis(f"data_{s['name']}", ["unchanged", "free"]),
                     Axis(f"cap_{s['name']}", numeric=True, lo=1)]
        return Lattice(axes)

    def spec(self, name, point):
        st = self.streams()
        sp = Spec(name, [f"Generated by abs_dsl.py (family buffers, point {json.dumps(point, sort_keys=True)}):",
                         "independent streams; per stream: order, data, capacity."])
        SW = max(1, math.ceil(math.log2(2 * len(st) + 1)))
        sp.inp("sel", SW)
        for j, s in enumerate(st):
            f, fields = s["name"], [tuple(x) for x in s["fields"]]
            depth = int(point[f"cap_{f}"])
            order, data = point[f"order_{f}"], point[f"data_{f}"]
            CW = cw(depth)
            push, pop = f"e_push_{f}", f"e_pop_{f}"
            if data == "unchanged":
                for x, wd in fields:
                    sp.inp(f"{f}_{x}", wd)
            if order == "bag" and data == "unchanged":
                sp.inp(f"{f}_pick", clog2(depth))
            stored = fields if data == "unchanged" else []
            for k in range(depth):
                for x, wd in stored:
                    sp.reg(f"{f}_{x}_{k}", wd)
            sp.reg(f"{f}_cnt", CW)
            sp.out(f"ok_push_{f}", 1, f"{f}_cnt < {CW}'d{depth}")
            pick_ok = f" && {f}_pick < {f}_cnt" if (order == "bag" and stored) else ""
            sp.out(f"ok_pop_{f}", 1, f"{f}_cnt != {CW}'d0{pick_ok}")
            for x, wd in stored:
                if order == "fifo":
                    sp.out(f"{f}_{x}_o", wd, f"{f}_{x}_0")
                else:
                    e = f"{wd}'d0"
                    for k in reversed(range(depth)):
                        e = f"({f}_pick == {clog2(depth)}'d{k}) ? {f}_{x}_{k} : {e}"
                    sp.out(f"{f}_{x}_o", wd, e)
            sp.wire(push, 1, f"sel == {SW}'d{2 * j}")
            sp.wire(pop, 1, f"sel == {SW}'d{2 * j + 1}")
            for k in range(depth):
                for x, wd in stored:
                    r = f"{f}_{x}_{k}"
                    nxt = f"{f}_{x}_{k + 1}" if k + 1 < depth else f"{wd}'d0"
                    sp.upd(r, f"{push} && {f}_cnt == {CW}'d{k}", f"{f}_{x}")
                    if order == "fifo":
                        sp.upd(r, pop, nxt)
                    else:
                        # a bag's pop removes the picked entry: the entries above it move down
                        sp.upd(r, f"{pop} && {f}_pick <= {clog2(depth)}'d{k}", nxt)
            sp.upd(f"{f}_cnt", f"{push} && {f}_cnt < {CW}'d{depth}", f"{f}_cnt + {CW}'d1")
            sp.upd(f"{f}_cnt", f"{pop} && {f}_cnt != {CW}'d0", f"{f}_cnt - {CW}'d1")
            resp_push = [f"{f}_{x}" for x, _ in stored]
            resp_pop = [f"{f}_pick"] if (order == "bag" and stored) else []
            sp.chan(f"push_{f}", f"sel={2 * j}", f"ok_push_{f}", resp=resp_push)
            sp.chan(f"pop_{f}", f"sel={2 * j + 1}", f"ok_pop_{f}", resp=resp_pop,
                    obs=[f"{f}_{x}_o" for x, _ in stored])
        return sp

    def cert_spec(self, name, point):
        """The point's spec as a certificate checks it. A stream at (`bag`, `unchanged`) is stored in
        `cap` slots, each empty or full (`<s>_v_<k>`, `<s>_<f>_<k>`), with one push and one pop channel
        per slot (`push_<s>_<k>`, `pop_<s>_<k>`): a push fills an empty slot, a pop presents and empties
        a full one. Every channel's allow and presented words then read the state only (Moore), and
        events of different slots commute, so `sym_refmap specfacts` checks the point (the shared pop
        channel of `spec`, whose pick is a response word, is not Moore). The streams merged over
        their slots allow what a bag of `cap` entries allows. Every other stream is `spec`'s."""
        st = self.streams()
        if not any(point[f"order_{s['name']}"] == "bag" and point[f"data_{s['name']}"] == "unchanged" for s in st):
            return self.spec(name, point)
        chans = self.cert_chans(point)
        SW = max(1, math.ceil(math.log2(len(chans) + 1)))
        sp = Spec(name, [f"Generated by abs_dsl.py (family buffers, point {json.dumps(point, sort_keys=True)}, slot form):",
                         "independent streams; per stream: order, data, capacity; a bag of unchanged data in slots."])
        sp.inp("sel", SW)
        sel = {c: j for j, c in enumerate(chans)}
        for s in st:
            f, fields = s["name"], [tuple(x) for x in s["fields"]]
            depth = int(point[f"cap_{f}"])
            order, data = point[f"order_{f}"], point[f"data_{f}"]
            if not (order == "bag" and data == "unchanged"):
                # the stream as `spec` writes it, with this point's channel numbering
                one = Buffers({"streams": [s]}).spec(name, {f"order_{f}": order, f"data_{f}": data, f"cap_{f}": depth})
                ren = {"sel == 1'd0": f"sel == {SW}'d{sel[('push', f, None)]}", "sel == 1'd1": f"sel == {SW}'d{sel[('pop', f, None)]}",
                       "sel == 2'd0": f"sel == {SW}'d{sel[('push', f, None)]}", "sel == 2'd1": f"sel == {SW}'d{sel[('pop', f, None)]}"}
                for n, w in one.inputs:
                    if n != "sel":
                        sp.inp(n, w)
                for n, w in one.regs:
                    sp.reg(n, w)
                for n, w, e in one.wires:
                    sp.wire(n, w, ren.get(e, e))
                for n, w, e in one.outs:
                    sp.out(n, w, e)
                for r, U in one.updates.items():
                    sp.updates[r] = list(U)
                for c in one.chans:
                    kind = "push" if c["name"].startswith("push_") else "pop"
                    sp.chan(c["name"], f"sel={sel[(kind, f, None)]}", c["allow"], c["resp"], c["obs"])
                continue
            for x, wd in fields:
                sp.inp(f"{f}_{x}", wd)
            for k in range(depth):
                sp.reg(f"{f}_v_{k}", 1)
                for x, wd in fields:
                    sp.reg(f"{f}_{x}_{k}", wd)
            for k in range(depth):
                pu, po = f"e_push_{f}_{k}", f"e_pop_{f}_{k}"
                sp.wire(pu, 1, f"sel == {SW}'d{sel[('push', f, k)]}")
                sp.wire(po, 1, f"sel == {SW}'d{sel[('pop', f, k)]}")
                sp.out(f"ok_push_{f}_{k}", 1, f"!{f}_v_{k}")
                sp.out(f"ok_pop_{f}_{k}", 1, f"{f}_v_{k}")
                sp.upd(f"{f}_v_{k}", pu, "1'b1")
                sp.upd(f"{f}_v_{k}", po, "1'b0")
                for x, wd in fields:
                    sp.out(f"{f}_{x}_o{k}", wd, f"{f}_{x}_{k}")
                    sp.upd(f"{f}_{x}_{k}", pu, f"{f}_{x}")
                    sp.upd(f"{f}_{x}_{k}", po, f"{wd}'d0")
                sp.chan(f"push_{f}_{k}", f"sel={sel[('push', f, k)]}", f"ok_push_{f}_{k}", resp=[f"{f}_{x}" for x, _ in fields])
                sp.chan(f"pop_{f}_{k}", f"sel={sel[('pop', f, k)]}", f"ok_pop_{f}_{k}", obs=[f"{f}_{x}_o{k}" for x, _ in fields])
        return sp

    def cert_chans(self, point):
        """The channels of `cert_spec`, in `sel` order: (kind, stream, slot) (slot None for a
        stream with one push and one pop channel)."""
        out = []
        for s in self.streams():
            f = s["name"]
            if point[f"order_{f}"] == "bag" and point[f"data_{f}"] == "unchanged":
                for k in range(int(point[f"cap_{f}"])):
                    out += [("push", f, k), ("pop", f, k)]
            else:
                out += [("push", f, None), ("pop", f, None)]
        return out

    def refmap_skeleton(self, point, slots):
        """slots: {stream: {"push": (fire, [resp ports]), "pop": (fire, [obs ports]),
        "push_req": (en, fires), "pop_req": (en, fires)}}. Ranks 0: a push waits on its producer,
        a pop on its consumer (a buffer whose ready is exactly "not full" and valid exactly
        "not empty")."""
        L, groups = [], []
        for j, s in enumerate(self.streams()):
            f = s["name"]
            data = point[f"data_{f}"]
            order = point[f"order_{f}"]
            depth = int(point[f"cap_{f}"])
            fields = [x for x, _ in s["fields"]]
            stored = fields if data == "unchanged" else []
            pushr = ",".join(f"{f}_{x}" for x in stored)
            popr = f"{f}_pick" if (order == "bag" and stored) else ""
            L.append(f"chan push_{f} sel:sel={2 * j}" + (f" resp:{pushr}" if pushr else "") +
                     f" allow:ok_push_{f} rank:rk0/sl_push_{f}")
            L.append(f"chan pop_{f} sel:sel={2 * j + 1}" + (f" resp:{popr}" if popr else "") +
                     (f" obs:{','.join(f'{f}_{x}_o' for x in stored)}" if stored else "") +
                     f" allow:ok_pop_{f} rank:rk0/sl_pop_{f}")
            regs = [f"{f}_{x}_{k}" for x in stored for k in range(depth)] + [f"{f}_cnt"]
            groups.append(regs)
        for s in self.streams():
            f = s["name"]
            data = point[f"data_{f}"]
            pf, pr = slots[f]["push"]
            of, oo = slots[f]["pop"]
            L.append(f"slot push_{f} {pf}" + (f" resp:{','.join(pr)}" if (pr and data == 'unchanged') else ""))
            L.append(f"slot pop_{f} {of}" + (f" obs:{','.join(oo)}" if (oo and data == 'unchanged') else ""))
        for s in self.streams():
            f = s["name"]
            L.append(f"req push_{f} en:{slots[f]['push_req'][0]} fires:{slots[f]['push_req'][1]}")
            L.append(f"req pop_{f} en:{slots[f]['pop_req'][0]} fires:{slots[f]['pop_req'][1]}")
        L += ["group " + ",".join(g) for g in groups]
        return L, [r for g in groups for r in g]

    def cert_skeleton(self, point, slots):
        """The `.refmap` lines of `cert_spec`'s channels: `refmap_skeleton`'s, with a slot-form bag
        stream's channels one per slot. `slots` as `refmap_skeleton`'s, plus for such a stream
        "push_at" and "pop_at": the implementation outputs that name the slot a push or a pop uses
        (a circular buffer's write and read pointers), so slot `push_<s>_<k>` fires on the push when
        `push_at` is k. Ranks 0, as `refmap_skeleton`'s; every channel of a stream waits on that
        stream's push or pop requirement."""
        st = self.streams()
        if not any(point[f"order_{s['name']}"] == "bag" and point[f"data_{s['name']}"] == "unchanged" for s in st):
            return self.refmap_skeleton(point, slots)
        chans = self.cert_chans(point)
        L, S, groups = [], {}, []
        req = {}
        for s in st:
            req[("push", s["name"])] = len(req) + 1
            req[("pop", s["name"])] = len(req) + 1
        for j, (kind, f, k) in enumerate(chans):
            s = next(x for x in st if x["name"] == f)
            fields = [x for x, _ in s["fields"]]
            data = point[f"data_{f}"]
            stored = fields if data == "unchanged" else []
            nm = f"{kind}_{f}" + ("" if k is None else f"_{k}")
            allow = f"ok_{kind}_{f}" + ("" if k is None else f"_{k}")
            if kind == "push":
                resp = ",".join(f"{f}_{x}" for x in stored)
                L.append(f"chan {nm} sel:sel={j}" + (f" resp:{resp}" if resp else "") + f" allow:{allow} rank:rk0/sl_{kind}_{f}")
            else:
                obs = ",".join(f"{f}_{x}_o" + ("" if k is None else str(k)) for x in stored)
                L.append(f"chan {nm} sel:sel={j}" + (f" obs:{obs}" if obs else "") + f" allow:{allow} rank:rk0/sl_{kind}_{f}")
            fire, words = slots[f][kind]
            if k is not None:
                fire = f"({fire})&out:{slots[f][kind + '_at']}=={k}"
            key = "resp" if kind == "push" else "obs"
            S.setdefault((f, kind), []).append(f"slot {nm} {fire}" + (f" {key}:{','.join(words)}" if (words and data == 'unchanged') else ""))
        for s in st:
            f = s["name"]
            depth = int(point[f"cap_{f}"])
            fields = [x for x, _ in s["fields"]]
            if point[f"order_{f}"] == "bag" and point[f"data_{f}"] == "unchanged":
                for k in range(depth):
                    groups.append([f"{f}_v_{k}"] + [f"{f}_{x}_{k}" for x in fields])
            else:
                stored = fields if point[f"data_{f}"] == "unchanged" else []
                groups.append([f"{f}_{x}_{k}" for x in stored for k in range(depth)] + [f"{f}_cnt"])
        # slots in stream order, a stream's pushes before its pops (a fall-through buffer), or its pops
        # first with "pop_first" (a stack whose push in the cycle of a pop takes the freed slot)
        SL = []
        for s in st:
            f = s["name"]
            order = ("pop", "push") if slots[f].get("pop_first") else ("push", "pop")
            for kind in order:
                SL += S.get((f, kind), [])
        R = []
        for s in st:
            f = s["name"]
            R.append(f"req push_{f} en:{slots[f]['push_req'][0]} fires:{slots[f]['push_req'][1]}")
            R.append(f"req pop_{f} en:{slots[f]['pop_req'][0]} fires:{slots[f]['pop_req'][1]}")
        return L + SL + R + ["group " + ",".join(g) for g in groups], [r for g in groups for r in g]

    def lean(self, name, point):
        st = self.streams()
        rows = []
        for s in st:
            f = s["name"]
            rows.append(f"  {{ name := \"{f}\", fields := [{', '.join(str(w) for _, w in s['fields'])}], "
                        f"order := .{point[f'order_{f}']}, data := .{point[f'data_{f}']}, cap := {point[f'cap_{f}']} }}")
        return "\n".join([
            "-- TEMPORARY: to be replaced by the user's spec",
            f"-- Generated by abs_dsl.py: the readable model of {name} (family buffers).",
            "import HDLProof.Abstraction.Templates",
            "open HDLProof.Abstraction.Templates",
            f"namespace AbsSpec.{lean_ident(name)}",
            "/-- The point: one stream per entry (order, data, capacity). -/",
            "def streams : List StreamPt := [\n" + ",\n".join(rows) + "]",
            "/-- The readable spec: `Templates.buffersSpec` at this point. -/",
            "def spec := buffersSpec streams",
            f"end AbsSpec.{lean_ident(name)}",
        ]) + "\n"


def lean_ident(s):
    return "".join(p[:1].upper() + p[1:] for p in s.replace("-", "_").split("_"))


def load_family_module(path):
    spec = importlib.util.spec_from_file_location(os.path.splitext(os.path.basename(path))[0], path)
    m = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = m
    spec.loader.exec_module(m)
    return m


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    mods = [argv[i + 1] for i, a in enumerate(argv) if a == "--family-module"]
    for m in mods:
        load_family_module(m)
    certf = "--cert" in argv
    argv = [a for a in argv if a != "--cert"]
    args = [a for i, a in enumerate(argv[1:], 1) if a != "--family-module" and argv[i - 1] != "--family-module"]
    cmd, pf = args[0], args[1]
    P = json.load(open(pf))
    fam = FAMILIES[P["family"]](P.get("params", {}))
    if cmd == "covers":
        lat = fam.lattice()
        for axis, q in lat.lower_covers(P["point"]):
            print(axis, json.dumps(q, sort_keys=True))
        return 0
    if cmd != "gen":
        print(__doc__, file=sys.stderr)
        return 2
    out = args[2]
    os.makedirs(out, exist_ok=True)
    name = P["name"]
    sp = fam.cert_spec(name, P["point"]) if (certf and hasattr(fam, "cert_spec")) else fam.spec(name, P["point"])
    open(os.path.join(out, f"{name}.sv"), "w").write(sp.verilog())
    open(os.path.join(out, f"{name}.specfacts"), "w").write(sp.specfacts(f"lean/{name}.dcert"))
    open(os.path.join(out, f"{name}_step.sv"), "w").write(sp.step_verilog())
    open(os.path.join(out, f"{name}.chans"), "w").write("\n".join(sp.chan_lines()) + "\n")
    ln = fam.lean(name, P["point"])
    if ln:
        open(os.path.join(out, f"{name}.lean"), "w").write(ln)
    print(f"{name}: {len(sp.regs)} registers ({sum(w for _, w in sp.regs)} bits), {len(sp.chans)} channels")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
