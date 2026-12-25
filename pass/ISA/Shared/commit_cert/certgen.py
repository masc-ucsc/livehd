#!/usr/bin/env python3
"""certgen: a certificate written from a small circuit description, and its bit-vector model.

LIFT's commit-level spec (`pass/ISA/Shared/LIFT/Commit.lean`, milestone M3c) has one certificate
per profile, `C_P`, which the refinement checker (`sym_refmap`) compares a core against. This
module writes such a certificate from a description in Python (a profile's file, in the
repository that verifies the core), so its nodes are
the description's, one for one, and their Lean meanings are known terms:

- `Circ`: the description. Sources (flops, inputs, constants) and nodes, each node one LiveHD
  certificate operator (`LGraphOp`): `Op_Sum` (2: a + b, 1: a - b), `Op_And`, `Op_Or`, `Op_Xor`,
  `Op_Not`, `Op_Ror` (reduction or), `Op_EQ`, `Op_ULT`, `Op_SLT`, `Op_SHL`, `Op_SRA`, `Op_MuxBool`,
  `Op_Sext`, `Op_GetMask` (a contiguous bit field). Every operand of a node is an earlier slot.
- `Circ.commit_outputs(...)`: the commit spec's eight observed words (fetch: pc, order, mode, ixl, intr;
  mem: the access and the registers read; wb: the retirement and halt) as outputs `o1`..`o8`, each the
  word of the current phase, and the wb phase's CSR reports (four words per CSR) as outputs `o9`..
- `Circ.literal(...)`: the certificate as a Lean literal (`DesignCert`), in lhd's literal form (the
  certificate half of `<top>_Lgraph.lean`, as `cert_module.py` cuts it). Its `.dcert` text is
  `Compiler.CertIO.renderCert` of the literal (`write_dcert.lean` writes it), so the text and the
  literal agree by construction; `sym_refmap emit:f1:... lit` checks it again with its guards.
- `Circ.io_json(...)`: the `_io.json` sidecar (port and flop names) the `.refmap` files use.
- `Circ.lean_nodes(...)`, `lean_bind(...)`, `lean_step(...)`: the bit-vector model and its proof,
  for any certificate: one `BitVec` definition per node (`v<slot>`, its `OpSpec` meaning;
  `LIFT/CertBV.lean`), one fact per binding
  of the reified step (`BindOK`), and `step_eq`: the reified step on an encoded state is the model's
  outputs and next flops.
- `Circ.lean_model_files(...)`: those three and the translation validation (`TV`, the reifier's
  `F.correct`) as the files of one Lean folder, for a profile's state map given as Lean terms.
- `Circ.run(...)`: the description evaluated in Python (the certificate's semantics), for tests.

Named nodes get Lean aliases (`abbrev <name> := v<slot>`) so that hand proofs can speak of wires.
"""
import json


def mask(w):
    return (1 << w) - 1


def sint(v, w):
    if w == 0:
        return 0
    return v - (1 << w) if v >= (1 << (w - 1)) else v


class Sig:
    """A signal: a source or a node of a `Circ`, with its width."""

    def __init__(self, circ, kind, idx, w):
        self.c, self.kind, self.idx, self.w = circ, kind, idx, w

    def __repr__(self):
        return f'Sig({self.kind}{self.idx}:{self.w})'


class Circ:
    def __init__(self):
        self.flops = []      # [name, width, din Sig or None]
        self.inputs = []     # [name, width] (ordinal = position)
        self.consts = {}     # (w, v) -> Sig
        self.const_list = []
        self.nodes = []      # (op, arg, w, [Sig], name or None)
        self.outputs = []    # (name, Sig)
        self.names = {}      # name -> Sig

    # ---- sources
    def flop(self, name, w):
        self.flops.append([name, w, None])
        return Sig(self, 'f', len(self.flops) - 1, w)

    def input(self, name, w):
        self.inputs.append([name, w])
        return Sig(self, 'i', len(self.inputs) - 1, w)

    def const(self, w, v):
        v &= mask(w)
        if (w, v) not in self.consts:
            self.consts[(w, v)] = Sig(self, 'c', len(self.const_list), w)
            self.const_list.append((w, v))
        return self.consts[(w, v)]

    def _node(self, op, w, deps, arg=None, name=None):
        assert w > 0, (op, w)
        for d in deps:
            assert isinstance(d, Sig), d
        self.nodes.append((op, arg, w, deps, name))
        s = Sig(self, 'n', len(self.nodes) - 1, w)
        if name:
            assert name not in self.names, name
            self.names[name] = s
        return s

    def name(self, s, name):
        """Name a node (a Lean alias for its definition)."""
        assert s.kind == 'n', s
        op, arg, w, deps, old = self.nodes[s.idx]
        assert old is None or old == name, (old, name)
        assert name not in self.names or self.names[name] is s, name
        self.nodes[s.idx] = (op, arg, w, deps, name)
        self.names[name] = s
        return s

    # ---- operators (all operands and results as described per operator)
    def getmask(self, a, lo, ln, name=None):
        """bits lo .. lo+ln-1 of a (ln bits)"""
        assert 0 < ln and lo + ln <= a.w
        return self._node('Op_GetMask', ln, [a, self.const(a.w, mask(ln) << lo)], name=name)

    def eq(self, a, b, name=None):
        assert a.w == b.w, (a, b)
        return self._node('Op_EQ', 1, [a, b], name=name)

    def eqk(self, a, k, name=None):
        return self.eq(a, self.const(a.w, k), name=name)

    def mux(self, s, f, t, name=None):
        """t if s is nonzero, else f"""
        assert s.w == 1 and f.w == t.w, (s, f, t)
        return self._node('Op_MuxBool', f.w, [s, f, t], name=name)

    def and_(self, *xs, name=None):
        assert len(xs) >= 2 and len({x.w for x in xs}) == 1, xs
        return self._node('Op_And', xs[0].w, list(xs), name=name)

    def or_(self, *xs, name=None):
        assert len(xs) >= 2 and len({x.w for x in xs}) == 1, xs
        return self._node('Op_Or', xs[0].w, list(xs), name=name)

    def zext(self, a, w, name=None):
        """a zero-extended to w bits (a one-operand Op_Or)"""
        assert w > a.w
        return self._node('Op_Or', w, [a], name=name)

    def xor(self, a, b, name=None):
        assert a.w == b.w
        return self._node('Op_Xor', a.w, [a, b], name=name)

    def not_(self, a, name=None):
        return self._node('Op_Not', a.w, [a], name=name)

    def ror(self, a, name=None):
        """1 if a is nonzero"""
        return self._node('Op_Ror', 1, [a], name=name)

    def add(self, a, b, name=None):
        assert a.w == b.w
        return self._node('Op_Sum', a.w, [a, b], arg=2, name=name)

    def sub(self, a, b, name=None):
        assert a.w == b.w
        return self._node('Op_Sum', a.w, [a, b], arg=1, name=name)

    def ult(self, a, b, name=None):
        assert a.w == b.w
        return self._node('Op_ULT', 1, [a, b], name=name)

    def slt(self, a, b, name=None):
        assert a.w == b.w
        return self._node('Op_SLT', 1, [a, b], name=name)

    def shl(self, a, b, w=None, name=None):
        """a (resized to w) shifted left by b"""
        return self._node('Op_SHL', w or a.w, [a, b], name=name)

    def sra(self, a, b, w=None, name=None):
        """a shifted right arithmetically by b, the result cut or sign-extended to w"""
        return self._node('Op_SRA', w or a.w, [a, b], name=name)

    def sext(self, a, w, name=None):
        """a (all its bits) sign-extended to w bits"""
        assert w > a.w
        return self._node('Op_Sext', w, [a, self.const(6, a.w)], name=name)

    def cat(self, *parts, name=None):
        """concatenation, most significant part first"""
        w = sum(p.w for p in parts)
        acc = []
        lo = 0
        for p in reversed(parts):
            z = self.zext(p, w) if p.w < w else p
            acc.append(self.shl(z, self.const(6, lo), w) if lo else z)
            lo += p.w
        return self._node('Op_Or', w, list(reversed(acc)), name=name) if len(acc) > 1 else acc[0]

    def muxk(self, sel, cases, default, name=None):
        """the case of `sel` (a list of (value, Sig)), else `default`"""
        acc = default
        for k, v in reversed(cases):
            acc = self.mux(self.eqk(sel, k), acc, v)
        if name:
            self.name(acc, name)
        return acc

    def commit_outputs(self, isF, isM, isX, fetch, mem, wb, w, csrs=()):
        """The commit spec's observed words o1..o8 (`LIFT/Commit.lean`, `Obs.ints`), as outputs `o1`..`o8` of
        width `w`: per word, the fetch phase's at fetch (`isF`), the mem phase's at mem (`isM`), the wb
        phase's at wb (`isX`), else 0. `fetch`: [pc, order, mode, ixl, intr] (words 1, 5, 6, 7, 8); `mem`:
        [addr, rmask, wmask, wdata, rs1, rs1 value, rs2, rs2 value] (words 1..8); `wb`: [rd, value, trap,
        pc_next, halt] (words 1..5); each a signal (zero-extended to `w`) or None for 0.
        `csrs`: the CSR reports of the wb phase, one [rmask, wmask, rdata, wdata] per CSR the profile
        reports, in its order (`Sem.csr`); they become outputs `o9`.. of 64 bits, four per CSR, each the wb
        phase's word at wb and 0 in every other phase (`Obs.ints` pads the other events with 0)."""
        z = self.const(w, 0)

        def fit(x):
            if x is None:
                return z
            return x if x.w == w else self.zext(x, w)
        fp = (fetch + [None] * 5)[:5]
        f = [fp[0], None, None, None, fp[1], fp[2], fp[3], fp[4]]
        m = (mem + [None] * 8)[:8]
        x = (wb + [None] * 8)[:8]
        for k in range(8):
            self.output(f'o{k + 1}', self.mux(isF, self.mux(isM, self.mux(isX, z, fit(x[k])), fit(m[k])), fit(f[k])))
        z64 = self.const(64, 0)
        k = 9
        for rep in csrs:
            assert len(rep) == 4, rep
            for x in rep:
                x = z64 if x is None else (x if x.w == 64 else self.zext(x, 64))
                self.output(f'o{k}', self.mux(isX, z64, x))
                k += 1

    def output(self, name, s):
        self.outputs.append((name, s))

    def din(self, f, s):
        assert f.kind == 'f' and s.w == self.flops[f.idx][1], (f, s)
        self.flops[f.idx][2] = s

    # ---- slots: flops, inputs, constants, then nodes
    def finish(self):
        assert all(f[2] is not None for f in self.flops), [f[0] for f in self.flops if f[2] is None]
        self.nf, self.ni, self.nc = len(self.flops), len(self.inputs), len(self.const_list)
        # sources: the flops, the used inputs (not input 0, the clock), the constants
        self.used_inputs = [k for k in range(self.ni) if k > 0]
        self.ns = self.nf + len(self.used_inputs) + self.nc
        return self

    def slot(self, s):
        if s.kind == 'f':
            return s.idx
        if s.kind == 'i':
            return self.nf + self.used_inputs.index(s.idx)
        if s.kind == 'c':
            return self.nf + len(self.used_inputs) + s.idx
        return self.ns + s.idx

    def width(self, r):
        if r < self.nf:
            return self.flops[r][1]
        if r < self.nf + len(self.used_inputs):
            return self.inputs[self.used_inputs[r - self.nf]][1]
        if r < self.ns:
            return self.const_list[r - self.nf - len(self.used_inputs)][0]
        return self.nodes[r - self.ns][2]

    def source(self, r):
        if r < self.nf:
            return ('flop', r, self.flops[r][1])
        if r < self.nf + len(self.used_inputs):
            k = self.used_inputs[r - self.nf]
            return ('input', k, self.inputs[k][1])
        w, v = self.const_list[r - self.nf - len(self.used_inputs)]
        return ('const', w, v)

    # ---- the certificate as a Lean literal (lhd's form)
    def literal(self, ns_name, const_name, header):
        L = ['-- ' + h for h in header] + [
            'import LeanSemanticPrimitives.Compiler.CertIOCodec', '',
            'set_option maxRecDepth 1000000', 'set_option maxHeartbeats 0', '',
            'open Compiler', '', f'namespace {ns_name}', '',
            '-- closed-term extraction is quadratic on a large array literal (cert_module.py)',
            'set_option compiler.extract_closed false', '',
            f'def {const_name} : DesignCert :=', '  {']
        srcs = []
        for r in range(self.ns):
            k = self.source(r)
            if k[0] == 'flop':
                srcs.append(f'SourceDesc.flopQ {k[1]} {k[2]}')
            elif k[0] == 'input':
                srcs.append(f'SourceDesc.input {k[1]} {k[2]}')
            else:
                srcs.append(f'SourceDesc.const {k[1]} ((Int.ofNat {k[2]}))')
        L.append('    sources  := #[')
        L += [('        ' if i == 0 else '      , ') + s for i, s in enumerate(srcs)]
        L.append('      ]')
        L.append('    nodes    := #[')
        for i, (op, arg, w, deps, _) in enumerate(self.nodes):
            o = f'LGraphOp.{op}' + (f' {arg}' if arg is not None else '')
            d = ', '.join(str(self.slot(x)) for x in deps)
            L.append(('        ' if i == 0 else '      , ') +
                     f'{{ op := {o}, width := {w}, deps := #[{d}], origin := {self.ns + i} }}')
        L.append('      ]')
        L.append('    outputs  := #[')
        for i, (n, s) in enumerate(self.outputs):
            L.append(('        ' if i == 0 else '      , ') + f'{{ slot := {self.slot(s)}, width := {s.w} }}')
        L.append('      ]')
        L.append('    flops    := #[')
        for i, (n, w, d) in enumerate(self.flops):
            L.append(('        ' if i == 0 else '      , ') +
                     f'{{ width := {w}, din := {self.slot(d)}, enable := none, resetPin := none, '
                     f'resetValue := (0), resetActiveLow := false, clock := 0, asyncReset := false }}')
        L.append('      ]')
        L.append('    memories := #[]')
        L.append('    clocks   := #[')
        L.append('        { name := "clk" }')
        L.append('      ]')
        L.append('  }')
        L += ['', f'end {ns_name}', '']
        return '\n'.join(L)

    def lean_model_files(self, lit_ns, lit_const, mod, lean_mod, params, args, flop_expr, input_expr,
                         enc_mod, input_fn, state_fn, name, hdr, seg=32):
        """{file name: text} of a certificate's translation validation and bit-vector model, the Lean
        modules `<lean_mod>.TV`, `.Nodes`, `.Bind` and `.Step` (namespace `mod`). The literal is the
        module `<lean_mod>` itself (`literal(...)` writes it) and `enc_mod` the profile's state map
        (its `input_fn` and `state_fn`, given as Lean terms over `params`)."""
        files = {}
        files['TV.lean'] = '\n'.join([
            '/- ' + hdr + ' -/', '/-',
            f"# {name}'s translation validation", '',
            f"LiveHD's reifier compiles {name}'s literal to a straight-line function `F` (chunks of at most",
            f'{seg} bindings) and proves it equal to the reference semantics, in the kernel:',
            f'`F.correct : ∀ e i st, F e i st = interpretDesign {lit_const} e i st`. Needs Mathlib (lake).', '-/',
            'import LeanSemanticPrimitives.Compiler.ReifyProof', f'import {lean_mod}', '',
            'set_option maxRecDepth 1000000', 'set_option maxHeartbeats 0', '', 'open Compiler', '',
            f'reify_design_chunked {lit_ns}.{lit_const} as {mod}.F size {seg}', '',
            f'prove_reified_chunked {lit_ns}.{lit_const} as {mod}.F size {seg}', ''])
        files['Nodes.lean'] = self.lean_nodes(mod, params, args, flop_expr, input_expr,
            [enc_mod, 'LIFT.CertBVDefs'],
            hdr + f" {name}'s bit-vector model: one definition per node, its operator's `OpSpec` meaning.")
        bind, nseg = self.lean_bind(mod, params, args, flop_expr, input_expr, f'{mod}.F', seg,
            [f'{lean_mod}.Nodes', f'{lean_mod}.TV', 'LIFT.CertBV'],
            hdr + ' One fact per binding of the reified step (`BindOK`), one per segment (`SegOK`).')
        files['Bind.lean'] = bind
        files['Step.lean'] = self.lean_step(mod, params, args, flop_expr, input_expr, f'{mod}.F',
            f'{lit_ns}.{lit_const}', input_fn, state_fn, nseg, seg, [f'{lean_mod}.Bind'],
            hdr + f" The reified step on {name}'s encoded states is the bit-vector model (`step_eq`).")
        return files

    def io_json(self, top):
        d = {
            'schema_version': 1, 'kind': 'lean_design_io', 'top': top,
            'runtime_input_arity': self.ni,
            'inputs': [{'name': n, 'ordinal': k, 'width': w, 'used_by_model': k > 0}
                       for k, (n, w) in enumerate(self.inputs)],
            'outputs': [{'name': n, 'ordinal': k, 'width': s.w, 'used_by_model': True}
                        for k, (n, s) in enumerate(self.outputs)],
            'clocks': [{'name': 'clk', 'ordinal': 0, 'implicit': False}],
            'flops': [{'name': n, 'ordinal': k, 'width': w} for k, (n, w, _) in enumerate(self.flops)],
            'memories': [],
        }
        return json.dumps(d, indent=2) + '\n'

    # ---- Python evaluation (the certificate's semantics; gen_sl/cert.py's `evalnode`)
    def run(self, flopvals, inputs):
        env = []
        for r in range(self.ns):
            k = self.source(r)
            if k[0] == 'flop':
                env.append(flopvals[k[1]] & mask(k[2]))
            elif k[0] == 'input':
                env.append(inputs[k[1]] & mask(k[2]))
            else:
                env.append(k[2] & mask(k[1]))
        for (op, arg, w, deps, _) in self.nodes:
            vals = [env[self.slot(d)] for d in deps]
            wids = [d.w for d in deps]
            env.append(evalnode(op, arg, w, vals, wids))
        outs = [env[self.slot(s)] for _, s in self.outputs]
        nxt = [env[self.slot(d)] for _, _, d in self.flops]
        return outs, nxt, env

    # ---- the Lean bit-vector model and its proof (gen_sl/gen_sb.py's scheme)
    def lean_ref(self, r, flop_expr, input_expr):
        if r < self.ns:
            k = self.source(r)
            if k[0] == 'flop':
                return flop_expr[k[1]]
            if k[0] == 'input':
                return input_expr[k[1]]
            return f'({k[2]}#{k[1]})'
        return f'(v{r} {self.args_use})'

    def node_lean(self, i, ref):
        """(binding literal, body, binding-lemma application) of node i"""
        op, arg, w, deps, _ = self.nodes[i]
        k = self.ns + i
        ds = [self.slot(d) for d in deps]
        W = [d.w for d in deps]
        D = ', '.join(str(d) for d in ds)
        sig = lambda d, wd: f'⟨{wd}, {ref(d)}⟩'
        if op == 'Op_Ror':
            a, = ds
            return (f'⟨.bv {w}, .rredOr {w} #[{D}]⟩',
                    f'(BitVec.ofBool (decide ({ref(a)} ≠ 0#{W[0]}))).setWidth {w}', 'bind_redor')
        if op == 'Op_EQ':
            a, b = ds
            return (f'⟨.bv {w}, .req {w} #[{D}]⟩',
                    f'(BitVec.ofBool (decide ({ref(a)} = {ref(b)}))).setWidth {w}', 'bind_eq')
        if op == 'Op_And':
            a0, rest = ds[0], ds[1:]
            args = ', '.join(sig(d, wd) for d, wd in zip(rest, W[1:]))
            return (f'⟨.bv {w}, .rand {w} #[{D}]⟩', f'andAll {w} {sig(a0, W[0])} [{args}]',
                    f'bind_and (args := [{args}]) {sig(a0, W[0])}')
        if op == 'Op_Or':
            args = ', '.join(sig(d, wd) for d, wd in zip(ds, W))
            return (f'⟨.bv {w}, .rorBits {w} #[{D}]⟩', f'orAll {w} [{args}]', f'bind_or (args := [{args}])')
        if op == 'Op_Xor':
            a, b = ds
            return (f'⟨.bv {w}, .rxor {w} #[{D}]⟩', f'{ref(a)}.setWidth {w} ^^^ {ref(b)}.setWidth {w}', 'bind_xor2')
        if op == 'Op_Not':
            a, = ds
            return (f'⟨.bv {w}, .rnot {w} {a}⟩', f'~~~({ref(a)}.setWidth {w})', 'bind_not')
        if op == 'Op_MuxBool':
            s, f, t = ds
            return (f'⟨.bv {w}, .rmux {w} {s} {f} {t}⟩',
                    f'if {ref(s)} ≠ 0#{W[0]} then {ref(t)}.setWidth {w} else {ref(f)}.setWidth {w}', 'bind_mux')
        if op == 'Op_SHL':
            a, b = ds
            return (f'⟨.bv {w}, .rshl {w} #[{D}]⟩', f'{ref(a)}.setWidth {w} <<< {ref(b)}.toNat', 'bind_shl')
        if op == 'Op_Sum':
            a, b = ds
            o = {2: '+', 1: '-'}[arg]
            return (f'⟨.bv {w}, .rsum {w} {arg} #[{D}]⟩', f'{ref(a)}.setWidth {w} {o} {ref(b)}.setWidth {w}',
                    {2: 'bind_add', 1: 'bind_sub'}[arg])
        if op == 'Op_ULT':
            a, b = ds
            cw = max(W)
            return (f'⟨.bv {w}, .rult {w} {a} {b}⟩',
                    f'(BitVec.ofBool (({ref(a)}.setWidth {cw}).ult ({ref(b)}.setWidth {cw}))).setWidth {w}',
                    f'bind_ult (cw := {cw})')
        if op == 'Op_SLT':
            a, b = ds
            cw = max(W)
            return (f'⟨.bv {w}, .rslt {w} {a} {b}⟩',
                    f'(BitVec.ofBool (({ref(a)}.signExtend {cw}).slt ({ref(b)}.signExtend {cw}))).setWidth {w}',
                    f'bind_slt (cw := {cw})')
        if op == 'Op_SRA':
            a, b = ds
            return (f'⟨.bv {w}, .rsra {w} {a} {b}⟩', f'({ref(a)}.sshiftRight {ref(b)}.toNat).signExtend {w}', 'bind_sra')
        if op == 'Op_Sext':
            a, b = ds
            return (f'⟨.bv {w}, .rsext {w} {a} {b}⟩', f'({ref(a)}.setWidth {ref(b)}.toNat).signExtend {w}', 'bind_sext')
        if op == 'Op_GetMask':
            a, m = ds
            km = self.source(m)
            assert km[0] == 'const'
            bits = [i for i in range(km[1]) if (km[2] >> i) & 1]
            lo, ln = bits[0], len(bits)
            assert bits == list(range(lo, lo + ln))
            return (f'⟨.bv {w}, .rgetMask {w} {a} {m}⟩', f'({ref(a)}.extractLsb\' {lo} {ln}).setWidth {w}',
                    f'bind_getmask (lo := {lo}) (len := {ln})')
        raise ValueError(op)

    def lean_nodes(self, mod_ns, params, args_use, flop_expr, input_expr, imports, header):
        """One `def v<slot> <params> : BitVec w` per node, the aliases of named nodes, and `phi`."""
        self.args_use = args_use
        ref = lambda r: self.lean_ref(r, flop_expr, input_expr)
        L = ['/- ' + header + ' -/'] + [f'import {m}' for m in imports] + [
            '', 'set_option maxRecDepth 100000', 'set_option linter.unusedVariables false', '',
            f'namespace {mod_ns}', 'open OpSpec Compiler LIFT.CertBV', '']
        for i in range(len(self.nodes)):
            k = self.ns + i
            _, body, _ = self.node_lean(i, ref)
            L.append(f'def v{k} {params} : BitVec {self.nodes[i][2]} := {body}')
        L.append('')
        L.append('/-! The named wires. -/')
        for i, (_, _, w, _, nm) in enumerate(self.nodes):
            if nm:
                L.append(f'abbrev {nm} {params} : BitVec {w} := v{self.ns + i} {args_use}')
        L.append('')
        N = self.ns + len(self.nodes)

        def tname(lo, hi):
            return 'phi' if (lo, hi) == (0, N) else f'phiT_{lo}_{hi}'
        out = []

        def tdefs(lo, hi):
            if hi - lo == 1:
                out.append(f'def {tname(lo, hi)} {params} (r : Nat) : CertVal := CertVal.bv (enc {ref(lo)})')
                return
            mid = (lo + hi) // 2
            tdefs(lo, mid)
            tdefs(mid, hi)
            out.append(f'def {tname(lo, hi)} {params} (r : Nat) : CertVal :=\n'
                       f'  if r < {mid} then {tname(lo, mid)} {args_use} r else {tname(mid, hi)} {args_use} r')
        tdefs(0, N)
        L.append('/-! The bit vector each slot holds, as a certificate value (`phi`). -/')
        L += out
        L += ['', f'end {mod_ns}', '']
        return '\n'.join(L)

    def lean_bind(self, mod_ns, params, args_use, flop_expr, input_expr, F, seg, imports, header):
        self.args_use = args_use
        ref = lambda r: self.lean_ref(r, flop_expr, input_expr)
        L = ['/- ' + header + ' -/'] + [f'import {m}' for m in imports] + [
            '', 'set_option maxRecDepth 100000', 'set_option maxHeartbeats 0', '',
            f'namespace {mod_ns}', 'open OpSpec Compiler LIFT.CertBV', '',
            f'variable {params}', '']
        for i in range(len(self.nodes)):
            k = self.ns + i
            bind, _, lem = self.node_lean(i, ref)
            L.append(f'theorem b{k} : BindOK (phi {args_use}) {k} {bind} := by\n'
                     f'  apply {lem}\n  all_goals first | decide | rfl')
        L.append('')
        nseg = (len(self.nodes) + seg - 1) // seg
        for j in range(nseg):
            lo = self.ns + j * seg
            hi = min(self.ns + (j + 1) * seg, self.ns + len(self.nodes))
            items = ', '.join(f'b{k} {args_use}' for k in range(lo, hi))
            L.append(f'theorem seg{j} : SegOK (phi {args_use}) {lo} {F}.seg{j} := ⟨{items}, trivial⟩')
        L += ['', f'end {mod_ns}', '']
        return '\n'.join(L), nseg

    def lean_step(self, mod_ns, params, args_use, flop_expr, input_expr, F, lit, input_fn, state_fn,
                  nseg, seg, imports, header):
        self.args_use = args_use
        ref = lambda r: self.lean_ref(r, flop_expr, input_expr)
        N = self.ns + len(self.nodes)
        srcp = []
        for r in range(self.ns):
            k = self.source(r)
            srcp.append({'flop': 'src_flop rfl', 'input': 'src_input rfl', 'const': 'src_const (by decide)'}[k[0]])
        outs = [(self.slot(s), s.w) for _, s in self.outputs]
        flops = [(self.slot(d), w) for _, w, d in self.flops]
        need = sorted(set([sl for sl, _ in outs] + [d for d, _ in flops]))
        T = ['/- ' + header + ' -/'] + [f'import {m}' for m in imports] + [
            '', 'set_option maxRecDepth 100000', 'set_option maxHeartbeats 0',
            'set_option linter.unusedVariables false', '',
            f'namespace {mod_ns}', 'open OpSpec Compiler Projection LIFT.CertBV', '']
        T.append(f'/-- The sources of the certificate on an encoded state hold `phi`. -/')
        T.append(f'theorem srcs_ok {params} :')
        T.append(f'    SrcOK (phi {args_use}) 0 ({lit}.sources.toList.map')
        T.append(f'      (sourceValue ({input_fn}) (StateM.denote ({state_fn})))) :=')
        T.append('  ⟨' + ',\n   '.join(srcp) + ', trivial⟩')
        T.append('')
        T.append('/-- After all bindings, the environment holds `phi` on every slot. -/')
        T.append(f'theorem env_ok {params} :')
        T.append(f'    Ag (phi {args_use}) (runBindings {F}.R.bindings.toList')
        T.append(f'      (sourceEnvArr {lit}.sources ({input_fn}) (StateM.denote ({state_fn})))) {N} := by')
        T.append(f'  have h0 := ag_src (srcs_ok {args_use})')
        T.append(f'  rw [{F}.R_bindings_eq]')
        prev, n = 'h0', self.ns
        for j in range(nseg):
            ln = min(seg, N - n)
            T.append(f"  have h{j + 1} := ag_pre (n' := {n + ln}) {F}.preL{j} {prev} (seg{j} {args_use}) rfl")
            prev, n = f'h{j + 1}', n + ln
        T.append(f'  exact {prev}')
        T.append('')
        for sl in need:
            T.append(f'theorem phi{sl} {params} : phi {args_use} {sl} = CertVal.bv (enc {ref(sl)}) := rfl')
        T.append('')
        T.append(f'theorem fires_C : fires (HDLProof.Sym.edgesAll {lit}) 0 = true := rfl')
        T.append('')
        T.append('/-- The final environment read as the reified step reads it (outputs and next flops). -/')
        T.append('def finish (e : ClockEdges) (st : RuntimeState) (c : SlotEnv) : RuntimeResult :=')
        T.append('  { outputs := #[%s],' % ', '.join(f'bv_resize {w} (refBV c {sl})' for sl, w in outs))
        T.append('    nextState := { flops := #[%s], mems := #[] } }' % ', '.join(
            f'flopNextV {w} (refBV c {d}) none none (Int.ofNat 0) false (flopAt st {j}) (fires e 0) false'
            for j, (d, w) in enumerate(flops)))
        T.append('')
        T.append(f'/-- The certificate\'s outputs on an encoded state, as the model\'s bit vectors. -/')
        T.append(f'def outs {params} : Array BV :=')
        T.append('  #[%s]' % ', '.join(f'enc {ref(sl)}' for sl, _ in outs))
        T.append(f'/-- The certificate\'s next flops on an encoded state, as the model\'s bit vectors. -/')
        T.append(f'def nexts {params} : Array BV :=')
        T.append('  #[%s]' % ', '.join(f'enc {ref(d)}' for d, _ in flops))
        T.append('')
        T.append('/-- **The certificate\'s step on encoded states, as bit vectors**: its outputs and next')
        T.append('flops are `outs` and `nexts`. -/')
        T.append(f'theorem step_eq {params} :')
        T.append(f'    {F} (HDLProof.Sym.edgesAll {lit}) ({input_fn}) (StateM.denote ({state_fn}))')
        T.append(f'      = {{ outputs := outs {args_use}, nextState := {{ flops := nexts {args_use}, mems := #[] }} }} := by')
        T.append(f'  have hc := env_ok {args_use}')
        T.append(f'  have hF : {F} (HDLProof.Sym.edgesAll {lit}) ({input_fn}) (StateM.denote ({state_fn}))')
        T.append(f'      = finish (HDLProof.Sym.edgesAll {lit}) (StateM.denote ({state_fn}))')
        T.append(f'          (runBindings {F}.R.bindings.toList (sourceEnvArr {lit}.sources ({input_fn})')
        T.append(f'            (StateM.denote ({state_fn})))) := by')
        T.append(f'    rw [← {F}.env_eq]; rfl')
        T.append('  rw [hF]')
        T.append('  simp only [finish, outs, nexts, %s]' % ', '.join(
            f'ag_ref hc (show {sl} < {N} by decide)' for sl in need))
        T.append('  simp only [%s, CertVal.asBV, bv_resize_enc, BitVec.setWidth_eq, fires_C, flopNextV_fire]'
                 % ', '.join(f'phi{sl}' for sl in need))
        T += ['', f'end {mod_ns}', '']
        return '\n'.join(T)


def evalnode(op, arg, w, vals, wids):
    """One node's value (gen_sl/cert.py)."""
    M = mask(w)
    if op == 'Op_And':
        r = vals[0] & M
        for v in vals[1:]:
            r &= v
        return r & M
    if op == 'Op_Or':
        r = 0
        for v in vals:
            r |= v
        return r & M
    if op == 'Op_Xor':
        r = 0
        for v in vals:
            r ^= v
        return r & M
    if op == 'Op_Ror':
        return (1 if any(v != 0 for v in vals) else 0) & M
    if op == 'Op_EQ':
        return (1 if all(v == vals[0] for v in vals[1:]) else 0) & M
    if op == 'Op_MuxBool':
        s, f, t = vals
        return (t if s != 0 else f) & M
    if op == 'Op_Not':
        return (~vals[0]) & M
    if op == 'Op_SHL':
        a, b = vals
        return 0 if b >= w else (a << b) & M
    if op == 'Op_Sum':
        s = sum(vals[:arg]) - sum(vals[arg:])
        return s & M
    if op == 'Op_ULT':
        return (1 if vals[0] < vals[1] else 0) & M
    if op == 'Op_SLT':
        return (1 if sint(vals[0], wids[0]) < sint(vals[1], wids[1]) else 0) & M
    if op == 'Op_SRA':
        x, k = vals
        xw = wids[0]
        if k >= xw:
            return (0 if xw == 0 or sint(x, xw) >= 0 else -1) & M
        return (sint(x, xw) >> k) & M
    if op == 'Op_Sext':
        a, n = vals
        aw = wids[0]
        if n == 0:
            return 0
        if n > aw:
            return a & M
        return sint(a & mask(n), n) & M
    if op == 'Op_GetMask':
        x, m = vals
        mw = wids[1]
        idxs = [i for i in range(mw) if (m >> i) & 1]
        r = 0
        for j, i in enumerate(idxs):
            if (x >> i) & 1:
                r |= 1 << j
        return r & M
    raise ValueError(op)
