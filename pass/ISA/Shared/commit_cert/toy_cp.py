#!/usr/bin/env python3
"""The toy profile's commit-level certificate C_toy (LIFT milestone M3c's self-test).

The toy profile (`LIFT/CommitToy.lean`) is a 2-bit machine: a pc and one register `acc`; an
instruction is a 2-bit word: 0 INC (acc + 1), 1 LD (acc := the word at address acc), 2 ST (the word at
address pc := acc), 3 HALT (a trap). INC, LD and ST read acc (reported as register 1); mode 3, ixl 1,
no trap handler. C_toy is `LIFT.Commit.spec CommitToy.sem 2`'s certificate (the order in 2 bits), written
by certgen (certgen.py) from the description below; `LIFT/CommitToyInterp.lean` proves it equal to the
spec on every state that is not halted by evaluating it in the kernel.

State (flops, in this order): ph (fetch 0, mem 1, wb 2, halt 3), pc, insn, ld, acc, ord (the order).
Inputs: clk (0, unused), rsp (1). Outputs: ok, tag, o1..o8 (`Obs.ints`'s words).

  toy_cp.py <outdir>   writes <outdir>/CommitToyCert.lean (the literal, namespace LIFT.CommitToy,
                       constant `toyC_designCert`), <outdir>/toyC_io.json, and the Lean modules of
                       LIFT/CommitToyCert/ (namespace LIFT.CommitToyCP): Enc (the state map), TV (translation
                       validation), Nodes, Bind and Step (certgen's bit-vector model and its proof, as for any
                       profile's certificate; lake builds them, commit_cert_test.sh)
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from certgen import Circ  # noqa: E402


def build():
    c = Circ()
    ph = c.flop('ph', 2)
    pc = c.flop('pc', 2)
    insn = c.flop('insn', 2)
    ld = c.flop('ld', 2)
    acc = c.flop('acc', 2)
    ord_ = c.flop('ord', 2)
    c.input('clk', 1)
    rsp = c.input('rsp', 2)
    z2 = c.const(2, 0)
    isF, isM, isX, isH = (c.eqk(ph, k) for k in range(4))
    oINC, oLD, oST, oHLT = (c.eqk(insn, k) for k in range(4))
    one = c.const(2, 1)
    pc1 = c.add(pc, one)
    # the access: LD reads address acc, ST writes acc to address pc
    mAddr = c.mux(oLD, c.mux(oST, z2, pc), acc)
    mR = c.mux(oLD, z2, one)
    mW = c.mux(oST, z2, one)
    mD = c.mux(oST, z2, acc)
    # the register read: acc, as register 1, by every instruction but HALT
    rs1 = c.mux(oHLT, one, z2)
    rs1v = c.mux(oHLT, acc, z2)
    # the retirement
    wr = c.or_(oINC, oLD)
    rd = c.mux(wr, z2, one)
    val = c.mux(oINC, c.mux(oLD, z2, ld), c.add(acc, one))
    trap = oHLT
    pcN = c.mux(trap, pc1, z2)
    c.output('ok', c.not_(isH))
    c.output('tag', ph)
    c.commit_outputs(isF, isM, isX, [pc, ord_, c.const(2, 3), one, None],
                     [mAddr, mR, mW, mD, rs1, rs1v, None, None], [rd, val, c.zext(trap, 2), pcN, c.zext(trap, 2)], 2)
    c.din(ph, c.mux(isF, c.mux(isM, c.mux(isX, c.const(2, 3), c.mux(trap, c.const(2, 0), c.const(2, 3))),
                                     c.const(2, 2)), c.const(2, 1)))
    c.din(pc, c.mux(isX, pc, pcN))
    c.din(insn, c.mux(isF, c.mux(isX, insn, z2), rsp))
    c.din(ld, c.mux(isM, c.mux(isX, ld, z2), rsp))
    c.din(acc, c.mux(isX, acc, c.mux(trap, c.mux(wr, acc, val), z2)))
    c.din(ord_, c.mux(isX, ord_, c.add(ord_, one)))
    return c.finish()


MOD = 'LIFT.CommitToyCP'
LEAN_MOD = 'LIFT.CommitToyCert'
PARAMS = '(s : LIFT.Commit.St LIFT.CommitToy.TA 2 2 × BitVec 2) (rv : BitVec 2)'
FLOPS = ['(phCode s.1.ph)', 's.1.a.pc', 's.1.insn', 's.1.ld', 's.1.a.acc', 's.2']


def enc_file(hdr):
    """the toy's state map: C_toy's flops of a commit state, and its inputs for a response"""
    return '\n'.join([
        '/- ' + hdr + ' -/', '/-', "# C_toy's states and events as its certificate sees them", '',
        "- `phCode`: the phase as C_toy's 2-bit flop `ph`;",
        "- `flops s`: C_toy's 6 flops of the commit state `s` and its order (ph, pc, insn, ld, acc, ord), each the encoding",
        "  (`OpSpec.enc`) of its field; `encode s`, that state as the refinement checker's spec state;",
        "- `input r`: the certificate's inputs (clk, rsp) for an event with response `r`.", '',
        'Mathlib-free.', '-/',
        'import LIFT.CommitToy', 'import LeanSemanticPrimitives.Translation.OpSpec', 'import HDLProof.Kit.Norm', '',
        f'namespace {MOD}', 'open OpSpec Compiler Projection LIFT.Commit', '',
        "/-- The phase as C_toy's `ph` flop: fetch 0, mem 1, wb 2, halt 3. -/",
        'def phCode : Phase → BitVec 2', '  | .fetch => 0', '  | .mem => 1', '  | .wb => 2', '  | .halt => 3', '',
        "/-- C_toy's flops of a commit state, in the certificate's order. -/",
        'def flops (s : St LIFT.CommitToy.TA 2 2 × BitVec 2) : List BV :=',
        '  [' + ', '.join(f'enc {e}' for e in FLOPS) + ']', '',
        '/-- The state map: a commit state as a spec state of the refinement checker. -/',
        'def encode (s : St LIFT.CommitToy.TA 2 2 × BitVec 2) : StateM := HDLProof.Kit.flopSt (flops s)', '',
        "/-- The certificate's inputs for an event with response `r`: clk (unused) and rsp. -/",
        'def input (r : BitVec 2) : RuntimeInput := #[mk_bv 1 0, enc r]', '',
        f'end {MOD}', ''])


if __name__ == '__main__':
    c = build()
    out = sys.argv[1]
    os.makedirs(os.path.join(out, 'CommitToyCert'), exist_ok=True)
    hdr = 'Generated by pass/ISA/Shared/commit_cert/toy_cp.py (certgen): do not edit.'
    open(os.path.join(out, 'CommitToyCert.lean'), 'w').write(c.literal('LIFT.CommitToy', 'toyC_designCert', [
        hdr, "The toy profile's commit-level certificate C_toy (LIFT M3c's self-test): sources occupy",
        f'0..{c.ns - 1} and node i occupies {c.ns}+i.']))
    open(os.path.join(out, 'toyC_io.json'), 'w').write(c.io_json('toyC'))
    files = {'Enc.lean': enc_file(hdr)}
    files.update(c.lean_model_files('LIFT.CommitToy', 'toyC_designCert', MOD, LEAN_MOD, PARAMS, 's rv',
        {j: e for j, e in enumerate(FLOPS)}, {1: 'rv'}, f'{LEAN_MOD}.Enc', 'input rv', 'encode s', 'C_toy', hdr))
    for name, text in files.items():
        open(os.path.join(out, 'CommitToyCert', name), 'w').write(text)
    print(f'toy_cp: {c.nf} flops, {c.ns} sources, {len(c.nodes)} nodes -> {out}')
