#!/usr/bin/env python3
"""The `pico` profile's commit-level certificate C_pico (LIFT milestone M3c).

C_pico is the certificate of `LIFT.Commit.spec LIFTRVSail.PicoCommit.sem` (LIFT/Commit.lean,
LIFTRVSail/Pico_Commit.lean): the `pico` profile (PicoRV32's RV32I, traps halt) at commit level.
It is written by `certgen` (pass/ISA/Shared/commit_cert/certgen.py) from the description below,
whose structure follows the Lean definitions (`decode`, `effect`, `alu`, `loadVal`, `strobes`,
`lanes` of Pico_Profile.lean; `accOf`, `retOf` of Pico_Commit.lean); LIFTRVSail/Pico_Commit_Cert/
proves it equal to the Lean spec on every state (translation validation, then the bit-vector model).

State (flops, in this order): ph (2 bits: fetch 0, mem 1, wb 2, halt 3), pc, insn, ld, x1..x31.
Inputs: clk (0, unused), rsp (1, the event's response word).
Outputs: ok (the event is allowed: not halted), tag (the phase), o1..o4 (`Obs.ints`'s words).

  pico_cp.py <outdir>   writes the Lean modules of LIFTRVSail/Pico_Commit_Cert/ into <outdir>: Lit
                        (the literal), Enc (the state map), TV (translation validation), Nodes, Bind,
                        Step (the bit-vector model and its proof), and pico_cp_io.json
  pico_cp.py --selftest N   compares the certificate with a Python transcription of the Lean spec
                        on N random states and responses (a test, not part of the proof)
"""
import os, sys, random
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..', 'Shared', 'commit_cert'))
from certgen import Circ, mask, sint  # noqa: E402

LIT_NS, LIT_CONST = 'LIFTRVSail.PicoCP', 'cpDesignCert'
MOD = 'LIFTRVSail.PicoCP'


def build():
    c = Circ()
    ph = c.flop('ph', 2)
    pc = c.flop('pc', 32)
    insn = c.flop('insn', 32)
    ld = c.flop('ld', 32)
    X = [c.flop(f'x{k}', 32) for k in range(1, 32)]
    c.input('clk', 1)
    rsp = c.input('rsp', 32)
    z32, z5, z4, z1, o1b = c.const(32, 0), c.const(5, 0), c.const(4, 0), c.const(1, 0), c.const(1, 1)

    isF = c.eqk(ph, 0, name='isF')
    isM = c.eqk(ph, 1, name='isM')
    isX = c.eqk(ph, 2, name='isX')
    isH = c.eqk(ph, 3, name='isH')

    # ---- decode (Pico_Profile.lean `decode`)
    opc = c.getmask(insn, 0, 7, name='opc')
    rd = c.getmask(insn, 7, 5, name='rd')
    f3 = c.getmask(insn, 12, 3, name='f3')
    rs1 = c.getmask(insn, 15, 5, name='rs1')
    rs2 = c.getmask(insn, 20, 5, name='rs2')
    f7 = c.getmask(insn, 25, 7, name='f7')
    F3 = [c.eqk(f3, k, name=f'f3_{k}') for k in range(8)]
    f7z = c.eqk(f7, 0, name='f7z')
    f7s = c.eqk(f7, 0b0100000, name='f7s')
    oLUI = c.eqk(opc, 0b0110111, name='oLUI')
    oAUIPC = c.eqk(opc, 0b0010111, name='oAUIPC')
    oJAL = c.eqk(opc, 0b1101111, name='oJAL')
    oJALR = c.eqk(opc, 0b1100111, name='oJALR')
    oBR = c.eqk(opc, 0b1100011, name='oBR')
    oLD = c.eqk(opc, 0b0000011, name='oLD')
    oST = c.eqk(opc, 0b0100011, name='oST')
    oOPI = c.eqk(opc, 0b0010011, name='oOPI')
    oOP = c.eqk(opc, 0b0110011, name='oOP')
    oMM = c.eqk(opc, 0b0001111, name='oMM')
    isJALR = c.and_(oJALR, F3[0], name='isJALR')
    isBR = c.and_(oBR, c.not_(c.or_(F3[2], F3[3])), name='isBR')
    isLD = c.and_(oLD, c.or_(F3[0], F3[1], F3[2], F3[4], F3[5]), name='isLD')
    isST = c.and_(oST, c.or_(F3[0], F3[1], F3[2]), name='isST')
    opiOK = c.or_(c.not_(c.or_(F3[1], F3[5])), c.and_(F3[1], f7z), c.and_(F3[5], c.or_(f7z, f7s)),
                  name='opiOK')
    isOPI = c.and_(oOPI, opiOK, name='isOPI')
    opOK = c.or_(f7z, c.and_(f7s, c.or_(F3[0], F3[5])), name='opOK')
    isOP = c.and_(oOP, opOK, name='isOP')
    isFENCE = c.and_(oMM, F3[0], name='isFENCE')
    legal = c.or_(oLUI, oAUIPC, oJAL, isJALR, isBR, isLD, isST, isOPI, isOP, isFENCE, name='legal')

    # immediates
    b31 = c.getmask(insn, 31, 1)
    immI = c.sext(c.getmask(insn, 20, 12), 32, name='immI')
    immS = c.sext(c.cat(c.getmask(insn, 25, 7), c.getmask(insn, 7, 5)), 32, name='immS')
    immB = c.sext(c.cat(b31, c.getmask(insn, 7, 1), c.getmask(insn, 25, 6), c.getmask(insn, 8, 4),
                        z1), 32, name='immB')
    immU = c.cat(c.getmask(insn, 12, 20), c.const(12, 0), name='immU')
    immJ = c.sext(c.cat(b31, c.getmask(insn, 12, 8), c.getmask(insn, 20, 1), c.getmask(insn, 21, 10),
                        z1), 32, name='immJ')

    # register reads (`getX`): x0 reads 0
    def rread(sel, nm):
        acc = z32
        for k in range(1, 32):
            acc = c.mux(c.eqk(sel, k), acc, X[k - 1])
        return c.name(acc, nm)
    rs1v = rread(rs1, 'rs1v')
    rs2v = rread(rs2, 'rs2v')

    # ---- the ALU (`alu`), operand b: rs2 for OP, the I-immediate otherwise
    opb = c.mux(oOP, immI, rs2v, name='opb')
    sh = c.getmask(opb, 0, 5, name='shamt')
    aADD = c.add(rs1v, opb, name='aADD')
    aSUB = c.sub(rs1v, opb, name='aSUB')
    aSLL = c.shl(rs1v, sh, name='aSLL')
    aSLT = c.zext(c.slt(rs1v, opb), 32, name='aSLT')
    aSLTU = c.zext(c.ult(rs1v, opb), 32, name='aSLTU')
    aXOR = c.xor(rs1v, opb, name='aXOR')
    aSRL = c.sra(c.zext(rs1v, 33), sh, 32, name='aSRL')
    aSRA = c.sra(rs1v, sh, name='aSRA')
    aOR = c.or_(rs1v, opb, name='aOR')
    aAND = c.and_(rs1v, opb, name='aAND')
    sub = c.and_(oOP, f7s, name='isSUB')
    alu = c.muxk(f3, [(0, c.mux(sub, aADD, aSUB)), (1, aSLL), (2, aSLT), (3, aSLTU), (4, aXOR),
                      (5, c.mux(f7s, aSRL, aSRA)), (6, aOR)], aAND, name='aluv')

    # ---- branches and jumps
    beq = c.eq(rs1v, rs2v, name='bEQ')
    blt = c.slt(rs1v, rs2v, name='bLT')
    bltu = c.ult(rs1v, rs2v, name='bLTU')
    taken = c.muxk(f3, [(0, beq), (1, c.not_(beq)), (4, blt), (5, c.not_(blt)), (6, bltu)],
                   c.not_(bltu), name='taken')
    pc4 = c.add(pc, c.const(32, 4), name='pc4')
    tJAL = c.add(pc, immJ, name='tJAL')
    tJALR = c.and_(c.add(rs1v, immI), c.const(32, mask(32) ^ 1), name='tJALR')
    tBR = c.add(pc, immB, name='tBR')
    misJAL = c.ror(c.getmask(tJAL, 0, 2), name='misJAL')
    misJALR = c.ror(c.getmask(tJALR, 0, 2), name='misJALR')
    misBR = c.ror(c.getmask(tBR, 0, 2), name='misBR')

    # ---- loads and stores
    addr = c.add(rs1v, c.mux(oST, immI, immS), name='addr')
    a10 = c.getmask(addr, 0, 2, name='a10')
    a0 = c.getmask(addr, 0, 1, name='a0')
    a1 = c.getmask(addr, 1, 1, name='a1')
    wsz = c.getmask(f3, 0, 2, name='wsz')
    wW = c.eqk(wsz, 2, name='wW')
    wH = c.eqk(wsz, 1, name='wH')
    mis = c.or_(c.and_(wW, c.ror(a10)), c.and_(wH, a0), name='mis')
    waddr = c.and_(addr, c.const(32, mask(32) ^ 3), name='waddr')
    uns = c.getmask(f3, 2, 1, name='uns')
    lane16 = c.mux(a1, c.getmask(ld, 0, 16), c.getmask(ld, 16, 16), name='lane16')
    lane8 = c.muxk(a10, [(0, c.getmask(ld, 0, 8)), (1, c.getmask(ld, 8, 8)), (2, c.getmask(ld, 16, 8))],
                   c.getmask(ld, 24, 8), name='lane8')
    ldH = c.mux(uns, c.sext(lane16, 32), c.zext(lane16, 32), name='ldH')
    ldB = c.mux(uns, c.sext(lane8, 32), c.zext(lane8, 32), name='ldB')
    ldv = c.mux(wW, c.mux(wH, ldB, ldH), ld, name='ldv')
    strb = c.mux(wW, c.mux(wH, c.shl(c.const(4, 1), a10), c.mux(a1, c.const(4, 0b0011), c.const(4, 0b1100))),
                 c.const(4, 0b1111), name='strb')
    d16 = c.getmask(rs2v, 0, 16)
    d8 = c.getmask(rs2v, 0, 8)
    drive = c.mux(wW, c.mux(wH, c.cat(d8, d8, d8, d8), c.cat(d16, d16)), rs2v, name='drive')
    smask = c.muxk(a10, [(0, c.const(32, 0x000000FF)), (1, c.const(32, 0x0000FF00)),
                         (2, c.const(32, 0x00FF0000))], c.const(32, 0xFF000000), name='bmask')
    hmask = c.mux(a1, c.const(32, 0x0000FFFF), c.const(32, 0xFFFF0000), name='hmask')
    lmask = c.mux(wW, c.mux(wH, smask, hmask), c.const(32, 0xFFFFFFFF), name='lmask')
    lanes = c.and_(drive, lmask, name='lanes')

    # ---- the instruction's access (`accOf`) and retirement (`retOf`)
    ldOK = c.and_(isLD, c.not_(mis), name='ldOK')
    stOK = c.and_(isST, c.not_(mis), name='stOK')
    accV = c.or_(ldOK, stOK, name='accV')
    mAddr = c.mux(accV, z32, waddr, name='mAddr')
    mRmask = c.mux(ldOK, z4, c.const(4, 0b1111), name='mRmask')
    mWmask = c.mux(stOK, z4, strb, name='mWmask')
    mWdata = c.mux(stOK, z32, lanes, name='mWdata')
    trap = c.or_(c.not_(legal), c.and_(oJAL, misJAL), c.and_(isJALR, misJALR),
                 c.and_(isBR, taken, misBR), c.and_(c.or_(isLD, isST), mis), name='trap')
    writes = c.or_(oLUI, oAUIPC, oJAL, isJALR, isLD, isOPI, isOP, name='writes')
    rdR = c.mux(c.and_(writes, c.not_(trap)), z5, rd, name='rdR')
    val = c.mux(oLUI, c.mux(oAUIPC, c.mux(c.or_(oJAL, isJALR), c.mux(isLD, alu, ldv), pc4),
                            c.add(pc, immU)), immU, name='val')
    valR = c.mux(c.eqk(rdR, 0), val, z32, name='valR')
    pcN = c.mux(trap, c.mux(oJAL, c.mux(isJALR, c.mux(c.and_(isBR, taken), pc4, tBR), tJALR), tJAL),
                z32, name='pcN')

    # ---- outputs
    c.output('ok', c.not_(isH, name='okw'))
    c.output('tag', ph)
    c.output('o1', c.mux(isF, c.mux(isM, c.zext(rdR, 32), mAddr), pc, name='o1w'))
    c.output('o2', c.mux(isM, c.mux(isX, z32, valR), c.zext(mRmask, 32), name='o2w'))
    c.output('o3', c.mux(isM, c.mux(isX, z32, c.zext(trap, 32)), c.zext(mWmask, 32), name='o3w'))
    c.output('o4', c.mux(isM, c.mux(isX, z32, pcN), mWdata, name='o4w'))

    # ---- next state
    c.din(ph, c.mux(isF, c.mux(isM, c.mux(isX, c.const(2, 3), c.mux(trap, c.const(2, 0), c.const(2, 3))),
                                     c.const(2, 2)), c.const(2, 1), name='ph_n'))
    c.din(pc, c.mux(isX, pc, pcN, name='pc_n'))
    c.din(insn, c.mux(isF, c.mux(isX, insn, z32), rsp, name='insn_n'))
    c.din(ld, c.mux(isM, c.mux(isX, ld, z32), rsp, name='ld_n'))
    for k in range(1, 32):
        hit = c.mux(c.eqk(rdR, k), X[k - 1], valR)
        c.din(X[k - 1], c.mux(isX, X[k - 1], c.mux(trap, hit, z32), name=f'x{k}_n'))
    return c.finish()


# ---- a Python transcription of the Lean spec (Pico_Profile.lean, Pico_Commit.lean), for --selftest
def bits(x, lo, n):
    return (x >> lo) & mask(n)


def sx(v, w):
    return sint(v & mask(w), w) & mask(32)


def decode(w):
    opc, rd, f3, rs1, rs2, f7 = bits(w, 0, 7), bits(w, 7, 5), bits(w, 12, 3), bits(w, 15, 5), bits(w, 20, 5), bits(w, 25, 7)
    immI = sx(bits(w, 20, 12), 12)
    immS = sx((bits(w, 25, 7) << 5) | bits(w, 7, 5), 12)
    immB = sx((bits(w, 31, 1) << 12) | (bits(w, 7, 1) << 11) | (bits(w, 25, 6) << 5) | (bits(w, 8, 4) << 1), 13)
    immU = bits(w, 12, 20) << 12
    immJ = sx((bits(w, 31, 1) << 20) | (bits(w, 12, 8) << 12) | (bits(w, 20, 1) << 11) | (bits(w, 21, 10) << 1), 21)
    if opc == 0x37: return ('lui', rd, immU)
    if opc == 0x17: return ('auipc', rd, immU)
    if opc == 0x6F: return ('jal', rd, immJ)
    if opc == 0x67: return ('jalr', rd, rs1, immI) if f3 == 0 else ('illegal',)
    if opc == 0x63:
        ops = {0: 'beq', 1: 'bne', 4: 'blt', 5: 'bge', 6: 'bltu', 7: 'bgeu'}
        return ('branch', ops[f3], rs1, rs2, immB) if f3 in ops else ('illegal',)
    if opc == 0x03:
        wd = {0: ('b', False), 1: ('h', False), 2: ('w', False), 4: ('b', True), 5: ('h', True)}
        return ('load', wd[f3][0], wd[f3][1], rd, rs1, immI) if f3 in wd else ('illegal',)
    if opc == 0x23:
        wd = {0: 'b', 1: 'h', 2: 'w'}
        return ('store', wd[f3], rs1, rs2, immS) if f3 in wd else ('illegal',)
    if opc == 0x13:
        tab = {0: 'add', 2: 'slt', 3: 'sltu', 4: 'xor', 6: 'or', 7: 'and'}
        if f3 in tab: return ('opimm', tab[f3], rd, rs1, immI)
        if f3 == 1: return ('opimm', 'sll', rd, rs1, immI) if f7 == 0 else ('illegal',)
        if f7 == 0: return ('opimm', 'srl', rd, rs1, immI)
        if f7 == 0x20: return ('opimm', 'sra', rd, rs1, immI)
        return ('illegal',)
    if opc == 0x33:
        if f7 == 0:
            return ('op', ['add', 'sll', 'slt', 'sltu', 'xor', 'srl', 'or', 'and'][f3], rd, rs1, rs2)
        if f7 == 0x20 and f3 in (0, 5):
            return ('op', {0: 'sub', 5: 'sra'}[f3], rd, rs1, rs2)
        return ('illegal',)
    if opc == 0x0F: return ('fence',) if f3 == 0 else ('illegal',)
    return ('illegal',)


def alu(op, a, b):
    M = mask(32)
    s = b & 31
    return {'add': (a + b) & M, 'sub': (a - b) & M, 'sll': (a << s) & M,
            'slt': int(sint(a, 32) < sint(b, 32)), 'sltu': int(a < b), 'xor': a ^ b,
            'srl': a >> s, 'sra': (sint(a, 32) >> s) & M, 'or': a | b, 'and': a & b}[op]


def getx(x, i):
    return 0 if i == 0 else x[i - 1]


def effect(i, pc, x):
    M = mask(32)
    k = i[0]
    if k == 'lui': return ('next', i[1], i[2])
    if k == 'auipc': return ('next', i[1], (pc + i[2]) & M)
    if k == 'jal': return ('jump', i[1], (pc + 4) & M, (pc + i[2]) & M)
    if k == 'jalr': return ('jump', i[1], (pc + 4) & M, ((getx(x, i[2]) + i[3]) & M) & ~1 & M)
    if k == 'branch':
        a, b = getx(x, i[2]), getx(x, i[3])
        t = {'beq': a == b, 'bne': a != b, 'blt': sint(a, 32) < sint(b, 32), 'bge': not sint(a, 32) < sint(b, 32),
             'bltu': a < b, 'bgeu': not a < b}[i[1]]
        return ('branch', t, (pc + i[4]) & M)
    if k == 'load': return ('load', i[1], i[2], i[3], (getx(x, i[4]) + i[5]) & M)
    if k == 'store': return ('store', i[1], (getx(x, i[2]) + i[4]) & M, getx(x, i[3]))
    if k == 'opimm': return ('next', i[2], alu(i[1], getx(x, i[3]), i[4]))
    if k == 'op': return ('next', i[2], alu(i[1], getx(x, i[3]), getx(x, i[4])))
    if k == 'fence': return ('next', 0, 0)
    return ('illegal',)


def misaligned(wd, a):
    return {'w': a & 3 != 0, 'h': a & 1 == 1, 'b': False}[wd]


def loadval(wd, u, a, d):
    if wd == 'w': return d
    if wd == 'h':
        v = (d >> 16) & 0xFFFF if (a >> 1) & 1 else d & 0xFFFF
        return v if u else sx(v, 16)
    v = (d >> ((a & 3) * 8)) & 0xFF
    return v if u else sx(v, 8)


def strobes(wd, a):
    if wd == 'w': return 0xF
    if wd == 'h': return 0xC if (a >> 1) & 1 else 0x3
    return 1 << (a & 3)


def lanes(wd, a, v):
    drive = {'w': v, 'h': ((v & 0xFFFF) << 16) | (v & 0xFFFF), 'b': (v & 0xFF) * 0x01010101}[wd]
    m = strobes(wd, a)
    sm = sum(0xFF << (8 * i) for i in range(4) if (m >> i) & 1)
    return drive & sm


def spec_step(st, r):
    """(outs, next) of the Lean spec (Commit.spec Pico.sem) in the certificate's encoding"""
    ph, pc, insn, ld, x = st
    M = mask(32)
    if ph == 3:
        return [0, 3, None, None, None, None], (ph, pc, insn, ld, x)
    if ph == 0:
        return [1, 0, pc, 0, 0, 0], (1, pc, r, ld, x)
    e = effect(decode(insn), pc, x)
    if e[0] == 'load':
        acc = (0, 0, 0, 0) if misaligned(e[1], e[4]) else (e[4] & ~3 & M, 0xF, 0, 0)
    elif e[0] == 'store':
        acc = (0, 0, 0, 0) if misaligned(e[1], e[2]) else (e[2] & ~3 & M, 0, strobes(e[1], e[2]), lanes(e[1], e[2], e[3]))
    else:
        acc = (0, 0, 0, 0)
    if ph == 1:
        return [1, 1, acc[0], acc[1], acc[2], acc[3]], (2, pc, insn, r, x)
    trap = (0, 0, True, 0)
    wv = lambda rd, v: 0 if rd == 0 else v
    k = e[0]
    if k == 'next': ret = (e[1], wv(e[1], e[2]), False, (pc + 4) & M)
    elif k == 'jump': ret = trap if e[3] & 3 else (e[1], wv(e[1], e[2]), False, e[3])
    elif k == 'branch': ret = trap if e[1] and e[2] & 3 else (0, 0, False, e[2] if e[1] else (pc + 4) & M)
    elif k == 'load': ret = trap if misaligned(e[1], e[4]) else (e[3], wv(e[3], loadval(e[1], e[2], e[4], ld)), False, (pc + 4) & M)
    elif k == 'store': ret = trap if misaligned(e[1], e[2]) else (0, 0, False, (pc + 4) & M)
    else: ret = trap
    outs = [1, 2, ret[0], ret[1], int(ret[2]), ret[3]]
    if ret[2]:
        return outs, (3, 0, 0, 0, [0] * 31)
    x2 = list(x)
    if ret[0] != 0:
        x2[ret[0] - 1] = ret[1]
    return outs, (0, ret[3], 0, 0, x2)


def selftest(c, n, seed=1):
    rnd = random.Random(seed)
    OPC = [0x37, 0x17, 0x6F, 0x67, 0x63, 0x03, 0x23, 0x13, 0x33, 0x0F, 0x73, 0x0B]
    bad = 0
    for t in range(n):
        ph = rnd.randrange(4)
        w = rnd.getrandbits(32)
        if rnd.random() < 0.9:
            w = (w & ~0x7F) | rnd.choice(OPC)
        if rnd.random() < 0.3:
            w &= ~(0x7F << 25)
            w |= rnd.choice([0, 0x20]) << 25
        x = [rnd.choice([rnd.getrandbits(32), rnd.getrandbits(3), 0xFFFFFFFF, 0x80000000]) for _ in range(31)]
        pc = rnd.getrandbits(32) & ~3 if rnd.random() < 0.9 else rnd.getrandbits(32)
        ld = rnd.getrandbits(32)
        insn = w if ph in (1, 2) else rnd.choice([0, w])
        ldv = ld if ph == 2 else rnd.choice([0, ld])
        st = (ph, pc, insn, ldv, x)
        r = rnd.getrandbits(32)
        outs, nxt, _ = c.run([ph, pc, insn, ldv] + x, {1: r})
        eo, en = spec_step(st, r)
        en = [en[0], en[1], en[2], en[3]] + list(en[4])
        ok = all(a == b for a, b in zip(outs, eo) if b is not None) and nxt == en
        if not ok:
            bad += 1
            if bad <= 5:
                print('DIFF', hex(w), st[:4], 'outs', outs, eo, 'next', nxt[:4], en[:4])
    print(f'pico_cp selftest: {n} random states, {bad} differences')
    return bad


LEAN_DIR = 'LIFTRVSail/Pico_Commit_Cert'
LEAN_MOD = 'LIFTRVSail.Pico_Commit_Cert'
PARAMS = '(s : LIFT.Commit.St LIFTRVSail.PicoCommit.ArchSt 32 32) (rv : BitVec 32)'
ARGS = 's rv'


def flop_exprs(c):
    e = {0: '(phCode s.ph)', 1: 's.a.pc', 2: 's.insn', 3: 's.ld'}
    for k in range(1, 32):
        e[3 + k] = f's.a.x[{k - 1}]'
    return [e[j] for j in range(c.nf)]


def lean_files(c, hdr):
    """{relative path: text} of the generated Lean modules"""
    fx = flop_exprs(c)
    ix = {1: 'rv'}
    seg = 32
    files = {}
    files['Lit.lean'] = c.literal(LIT_NS, LIT_CONST, [
        hdr, "The `pico` profile's commit-level certificate C_pico (LIFT M3c): sources occupy",
        f'0..{c.ns - 1} and node i occupies {c.ns}+i.'])
    enc = ['/- ' + hdr + ' -/',
           '/-',
           "# C_pico's states and events as its certificate sees them (LIFT M3c)",
           '',
           "- `phCode`: the phase as C_pico's 2-bit flop `ph`;",
           "- `flops s`: C_pico's 35 flops of the commit state `s` (ph, pc, insn, ld, x1..x31), each the",
           '  encoding (`OpSpec.enc`) of its field; `encode s`, that state as the refinement checker\'s',
           '  spec state;',
           "- `input r`: the certificate's inputs (clk, rsp) for an event with response `r`.",
           '',
           'Mathlib-free.',
           '-/',
           'import LIFTRVSail.Pico_Commit', 'import LeanSemanticPrimitives.Translation.OpSpec',
           'import HDLProof.Kit.Norm', '', f'namespace {MOD}', 'open OpSpec Compiler Projection LIFT.Commit', '',
           "/-- The phase as C_pico's `ph` flop: fetch 0, mem 1, wb 2, halt 3. -/",
           'def phCode : Phase → BitVec 2', '  | .fetch => 0', '  | .mem => 1', '  | .wb => 2', '  | .halt => 3', '',
           "/-- C_pico's flops of a commit state, in the certificate's order. -/",
           'def flops (s : St PicoCommit.ArchSt 32 32) : List BV :=',
           '  [' + ', '.join(f'enc {e}' for e in fx) + ']', '',
           '/-- The state map: a commit state as a spec state of the refinement checker. -/',
           'def encode (s : St PicoCommit.ArchSt 32 32) : StateM := HDLProof.Kit.flopSt (flops s)', '',
           "/-- The certificate's inputs for an event with response `r`: clk (unused) and rsp. -/",
           'def input (r : BitVec 32) : RuntimeInput := #[mk_bv 1 0, enc r]', '',
           f'end {MOD}', '']
    files['Enc.lean'] = '\n'.join(enc)
    files['TV.lean'] = '\n'.join([
        '/- ' + hdr + ' -/', '/-',
        "# C_pico's translation validation (LIFT M3c, as R1-L1 for S)", '',
        "LiveHD's reifier compiles C_pico's literal to a straight-line function `F` (chunks of at most",
        '32 bindings) and proves it equal to the reference semantics, in the kernel:',
        '`F.correct : ∀ e i st, F e i st = interpretDesign cpDesignCert e i st`. Needs Mathlib (lake).', '-/',
        'import LeanSemanticPrimitives.Compiler.ReifyProof', f'import {LEAN_MOD}.Lit', '',
        'set_option maxRecDepth 1000000', 'set_option maxHeartbeats 0', '', 'open Compiler', '',
        f'reify_design_chunked {LIT_NS}.{LIT_CONST} as {MOD}.F size {seg}', '',
        f'prove_reified_chunked {LIT_NS}.{LIT_CONST} as {MOD}.F size {seg}', ''])
    files['Nodes.lean'] = c.lean_nodes(MOD, PARAMS, ARGS, fx, ix,
        [f'{LEAN_MOD}.Enc', 'LIFT.CertBVDefs'],
        hdr + " C_pico's bit-vector model: one definition per node, its operator's `OpSpec` meaning.")
    bind, nseg = c.lean_bind(MOD, PARAMS, ARGS, fx, ix, f'{MOD}.F', seg,
        [f'{LEAN_MOD}.Nodes', f'{LEAN_MOD}.TV', 'LIFT.CertBV'],
        hdr + ' One fact per binding of the reified step (`BindOK`), one per segment (`SegOK`).')
    files['Bind.lean'] = bind
    files['Step.lean'] = c.lean_step(MOD, PARAMS, ARGS, fx, ix, f'{MOD}.F', f'{LIT_NS}.{LIT_CONST}',
        'input rv', 'encode s', nseg, seg, [f'{LEAN_MOD}.Bind'],
        hdr + " The reified step on C_pico's encoded states is the bit-vector model (`step_eq`).")
    return files


if __name__ == '__main__':
    c = build()
    if sys.argv[1] == '--selftest':
        sys.exit(1 if selftest(c, int(sys.argv[2])) else 0)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    hdr = 'Generated by pass/ISA/RISCV/Sail_Refined_Simulator/commit_cert/pico_cp.py (certgen): do not edit.'
    for name, text in lean_files(c, hdr).items():
        open(os.path.join(out, name), 'w').write(text)
    open(os.path.join(out, 'pico_cp_io.json'), 'w').write(c.io_json('pico_cp'))
    print(f'pico_cp: {c.nf} flops, {c.ns} sources, {len(c.nodes)} nodes, {len(c.outputs)} outputs -> {out}')
