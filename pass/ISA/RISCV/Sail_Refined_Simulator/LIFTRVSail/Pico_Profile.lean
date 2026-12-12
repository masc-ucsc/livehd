/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the `pico` profile as a reference (PicoRV32's RV32I; milestone M3b)

`ISA_Profile.pico` names the profile. This module is its reference, `Pico.ref : LIFT.IsaRef Pico.State`,
and its engine `Pico.engine`, the reference itself run step by step (`IsaEngine.ofStep`; its contract
is `engine_sound`). One step executes one instruction and records what PicoRV32 shows of it on its
ports (`Tx`): its bus transactions in PicoRV32's order, each with the memory's response word, and
its retirement (pc, instruction word, trap). `txs s` is the record of the step from `s`;
`trace img n` is the record of the first `n` steps from the image.

## The configuration

PicoRV32 (YosysHQ/picorv32), the fork the RTL proof of milestone M3b uses (rev 85e0b17, "Make FENCE
ignore its rd field"), with that proof's parameters: COMPRESSED_ISA=0, CATCH_MISALIGN=1,
CATCH_ILLINSN=1, ENABLE_COUNTERS=0, ENABLE_PCPI=0, ENABLE_MUL=0, ENABLE_DIV=0, ENABLE_IRQ=0,
PROGADDR_RESET=0. Line numbers below are that fork's `picorv32.v`.

## The rules, each with its source

The instructions are RV32I as the RISC-V unprivileged spec defines them (chapter "RV32I Base Integer
Instruction Set": the encodings, the immediates, the results; `decode`, `effect`). PicoRV32's rules
on top:

1. **Legal words** (`decode`): the RV32I instructions except ECALL and EBREAK, and FENCE as any word
   with opcode MISC-MEM and funct3 000 (picorv32.v:1101). Every other word is illegal
   (picorv32.v:687-692, `instr_trap`): every SYSTEM word (ECALL, EBREAK, the CSR instructions; the
   counter reads too, since ENABLE_COUNTERS=0, picorv32.v:1095-1098), FENCE.I, the M and A
   extensions, the shifts by an immediate whose funct7 is not 0000000 (or 0100000 for SRAI), JALR with
   funct3 not 000.
2. **A trap halts** (README, "An illegal instruction or bus error while the illegal instruction or
   bus error interrupt is disabled will cause the processor to halt"; picorv32.v:1500-1501 raises
   `trap` and stays): the instruction retires with trap = 1 and the hart stops (`done`). Its
   register write and its data access do not happen.
3. **Misaligned loads and stores trap** (CATCH_MISALIGN, picorv32.v:1935-1949): a word access at an
   address that is not a multiple of 4, a halfword access at an odd address. The access is never
   issued (picorv32.v:379-386).
4. **Misaligned jump targets trap** (CATCH_MISALIGN, picorv32.v:1951-1957, the fetch at a pc with bit 1
   set): JAL, JALR and taken branches whose target has bit 1 set (bit 0 is 0: the offsets of JAL
   and the branches are even, and JALR clears it).
5. **The bus**: a request is (mem_instr, mem_addr, mem_wstrb, mem_wdata), its address the word
   address (low two bits 0, picorv32.v:389), its data the written bytes in their lanes, 0 in the
   others (`Req`). The requests of one instruction, in order:
   - every instruction except JAL and JALR first fetches the word at pc + 4, the next word
     (the prefetch, picorv32.v:1580-1587); a load or store makes its data access after it
     (picorv32.v:1867-1870, 1893-1895);
   - a taken branch then fetches its target (picorv32.v:1824-1834): the prefetched word is dropped;
   - JAL and JALR fetch their target, the next word (picorv32.v:1580-1583, 1836-1840);
   - an illegal word makes no request before it retires; the prefetch of pc + 4 is issued after
     its retirement;
   - a misaligned jump target is still fetched, after the retirement; a taken branch's prefetch of
     pc + 4 comes before it;
   - a misaligned load or store: the prefetch, then the retirement; no data access.
6. **The word kept** (picorv32.v:803-806, 835-838, reported at 1998): a fetched word whose low two
   bits are not 11 is kept as its low half, zero-extended (`tw`). With COMPRESSED_ISA=0 such a word
   is illegal either way; the retirement reports the word kept.
7. **Reset** (PROGADDR_RESET=0): the first step fetches the word at address 0 and nothing else.
8. **The start**: the registers are 0 (PicoRV32 does not reset its register file, REGS_INIT_ZERO=0:
   M3b's instance assumes the RTL's run starts with them at 0); the memory is the program image's.

The memory answers every request with the word at its address and then takes its write (`issue`):
a store's response is the word before the store, and PicoRV32 ignores it.

## What is proved about it, and what is not

- Here: `engine_sound` (the engine's contract), `trace_mem` (every response in the record is the
  memory's answer: the image's word after the earlier requests' writes).
- pico_proofs (M3b): the reference's run refines Run 3's ISA spec S, and through it a PicoRV32 core
  that passed its refinement check shows the same record on its ports.
- `Pico_Arch_Proof.lean` (R1-L6): this profile is route 1's `Arch_Model` on the pico platform, step by
  step, on the pico class (`Pico_Arch.lean`: no CSR instruction, MRET, WFI, FENCE.I or reserved
  FENCE.TSO encoding; no store into the prefetched word), with traps that halt; and through the
  bridge, Sail's model. Tested against Sail and `Arch_Model` by `lift_lockstep pico`.
-/
import LIFT.RTL
import LIFT.Mem
import LIFTRVSail.ISA_Profile

namespace LIFTRVSail.Pico

open LIFT

/-! ## Registers and memory -/

/-- x1..x31 (`x[k]` is register k + 1); x0 is not stored. -/
abbrev Regs := Vector (BitVec 32) 31

/-- Register `i`; x0 reads 0. -/
def getX (x : Regs) (i : BitVec 5) : BitVec 32 :=
  if h : i = 0 then 0 else x[i.toNat - 1]'(by have := i.isLt; omega)

/-- Write register `i`; a write to x0 changes nothing. -/
def setX (x : Regs) (i : BitVec 5) (v : BitVec 32) : Regs :=
  if h : i = 0 then x else x.set (i.toNat - 1) v (by have := i.isLt; omega)

/-- The word address of `a`: its low two bits cleared. -/
def wordAddr (a : BitVec 32) : BitVec 32 := a.extractLsb 31 2 ++ (0#2)

/-- The little-endian word at word address `a`. -/
def rd32 (m : LIFT.Mem) (a : BitVec 32) : BitVec 32 :=
  m (a.toNat + 3) ++ m (a.toNat + 2) ++ m (a.toNat + 1) ++ m a.toNat

/-- Write the bytes of `d` whose strobe bits are set into the word at `a`. -/
def wr32 (m : LIFT.Mem) (a : BitVec 32) (strb : BitVec 4) (d : BitVec 32) : LIFT.Mem :=
  fun k =>
    if k = a.toNat ∧ strb.getLsbD 0 then d.extractLsb 7 0
    else if k = a.toNat + 1 ∧ strb.getLsbD 1 then d.extractLsb 15 8
    else if k = a.toNat + 2 ∧ strb.getLsbD 2 then d.extractLsb 23 16
    else if k = a.toNat + 3 ∧ strb.getLsbD 3 then d.extractLsb 31 24
    else m k

/-! ## The bus -/

/-- A request on PicoRV32's memory interface: mem_instr, mem_addr (a word address), mem_wstrb and
the bytes written, in their lanes (0 in the lanes not strobed). -/
structure Req where
  instr : Bool
  addr  : BitVec 32
  wstrb : BitVec 4
  wdata : BitVec 32
  deriving DecidableEq, Repr, Inhabited

/-- The fetch of the word at `a`. -/
def fetch (a : BitVec 32) : Req := ⟨true, wordAddr a, 0, 0⟩

/-- The memory after a request: its strobed bytes written (a read or a fetch writes nothing). -/
def applyReq (m : LIFT.Mem) (q : Req) : LIFT.Mem :=
  if q.wstrb = 0 then m else wr32 m q.addr q.wstrb q.wdata

/-- The memory's answer to a request (the word at its address, before its write) and the memory
after it. -/
def issue (q : Req) (m : LIFT.Mem) : BitVec 32 × LIFT.Mem := (rd32 m q.addr, applyReq m q)

/-- What one step shows on PicoRV32's ports: a bus transaction (the request and the response word)
or a retirement (pc, the instruction word kept, trap). -/
inductive Tx where
  | bus (q : Req) (rdata : BitVec 32)
  | commit (pc insn : BitVec 32) (trap : Bool)
  deriving DecidableEq, Repr, Inhabited

/-! ## RV32I -/

/-- The integer operations of OP and OP-IMM. -/
inductive AluOp where
  | add | sub | sll | slt | sltu | xor | srl | sra | or | and
  deriving DecidableEq, Repr

/-- The branch conditions. -/
inductive BrOp where
  | beq | bne | blt | bge | bltu | bgeu
  deriving DecidableEq, Repr

/-- The access widths. -/
inductive Width where
  | b | h | w
  deriving DecidableEq, Repr

/-- The instructions PicoRV32 executes in this configuration (rule 1); every other word is
`illegal`. -/
inductive Instr where
  | lui (rd : BitVec 5) (imm : BitVec 32)
  | auipc (rd : BitVec 5) (imm : BitVec 32)
  | jal (rd : BitVec 5) (off : BitVec 32)
  | jalr (rd rs1 : BitVec 5) (off : BitVec 32)
  | branch (op : BrOp) (rs1 rs2 : BitVec 5) (off : BitVec 32)
  | load (wd : Width) (unsigned : Bool) (rd rs1 : BitVec 5) (off : BitVec 32)
  | store (wd : Width) (rs1 rs2 : BitVec 5) (off : BitVec 32)
  | opimm (op : AluOp) (rd rs1 : BitVec 5) (imm : BitVec 32)
  | op (op : AluOp) (rd rs1 rs2 : BitVec 5)
  | fence
  | illegal
  deriving DecidableEq, Repr

/-- The I-immediate: inst[31:20], sign-extended. -/
def immI (w : BitVec 32) : BitVec 32 := (w.extractLsb 31 20).signExtend 32
/-- The S-immediate: inst[31:25] ++ inst[11:7], sign-extended. -/
def immS (w : BitVec 32) : BitVec 32 := (w.extractLsb 31 25 ++ w.extractLsb 11 7).signExtend 32
/-- The B-immediate: inst[31] ++ inst[7] ++ inst[30:25] ++ inst[11:8] ++ 0, sign-extended. -/
def immB (w : BitVec 32) : BitVec 32 :=
  (w.extractLsb 31 31 ++ w.extractLsb 7 7 ++ w.extractLsb 30 25 ++ w.extractLsb 11 8 ++ (0#1)).signExtend 32
/-- The U-immediate: inst[31:12] ++ twelve zeros. -/
def immU (w : BitVec 32) : BitVec 32 := w.extractLsb 31 12 ++ (0#12)
/-- The J-immediate: inst[31] ++ inst[19:12] ++ inst[20] ++ inst[30:21] ++ 0, sign-extended. -/
def immJ (w : BitVec 32) : BitVec 32 :=
  (w.extractLsb 31 31 ++ w.extractLsb 19 12 ++ w.extractLsb 20 20 ++ w.extractLsb 30 21 ++ (0#1)).signExtend 32

/-- The RV32I decoder, with PicoRV32's legal words (rule 1). -/
def decode (w : BitVec 32) : Instr :=
  let opc : BitVec 7 := w.extractLsb 6 0
  let rd : BitVec 5 := w.extractLsb 11 7
  let f3 : BitVec 3 := w.extractLsb 14 12
  let rs1 : BitVec 5 := w.extractLsb 19 15
  let rs2 : BitVec 5 := w.extractLsb 24 20
  let f7 : BitVec 7 := w.extractLsb 31 25
  if opc = 0b0110111#7 then .lui rd (immU w)
  else if opc = 0b0010111#7 then .auipc rd (immU w)
  else if opc = 0b1101111#7 then .jal rd (immJ w)
  else if opc = 0b1100111#7 then (if f3 = 0#3 then .jalr rd rs1 (immI w) else .illegal)
  else if opc = 0b1100011#7 then
    (if f3 = 0#3 then .branch .beq rs1 rs2 (immB w)
     else if f3 = 1#3 then .branch .bne rs1 rs2 (immB w)
     else if f3 = 4#3 then .branch .blt rs1 rs2 (immB w)
     else if f3 = 5#3 then .branch .bge rs1 rs2 (immB w)
     else if f3 = 6#3 then .branch .bltu rs1 rs2 (immB w)
     else if f3 = 7#3 then .branch .bgeu rs1 rs2 (immB w)
     else .illegal)
  else if opc = 0b0000011#7 then
    (if f3 = 0#3 then .load .b false rd rs1 (immI w)
     else if f3 = 1#3 then .load .h false rd rs1 (immI w)
     else if f3 = 2#3 then .load .w false rd rs1 (immI w)
     else if f3 = 4#3 then .load .b true rd rs1 (immI w)
     else if f3 = 5#3 then .load .h true rd rs1 (immI w)
     else .illegal)
  else if opc = 0b0100011#7 then
    (if f3 = 0#3 then .store .b rs1 rs2 (immS w)
     else if f3 = 1#3 then .store .h rs1 rs2 (immS w)
     else if f3 = 2#3 then .store .w rs1 rs2 (immS w)
     else .illegal)
  else if opc = 0b0010011#7 then
    (if f3 = 0#3 then .opimm .add rd rs1 (immI w)
     else if f3 = 2#3 then .opimm .slt rd rs1 (immI w)
     else if f3 = 3#3 then .opimm .sltu rd rs1 (immI w)
     else if f3 = 4#3 then .opimm .xor rd rs1 (immI w)
     else if f3 = 6#3 then .opimm .or rd rs1 (immI w)
     else if f3 = 7#3 then .opimm .and rd rs1 (immI w)
     else if f3 = 1#3 then (if f7 = 0#7 then .opimm .sll rd rs1 (immI w) else .illegal)
     else if f7 = 0#7 then .opimm .srl rd rs1 (immI w)
     else if f7 = 0b0100000#7 then .opimm .sra rd rs1 (immI w)
     else .illegal)
  else if opc = 0b0110011#7 then
    (if f7 = 0#7 then
       (if f3 = 0#3 then .op .add rd rs1 rs2
        else if f3 = 1#3 then .op .sll rd rs1 rs2
        else if f3 = 2#3 then .op .slt rd rs1 rs2
        else if f3 = 3#3 then .op .sltu rd rs1 rs2
        else if f3 = 4#3 then .op .xor rd rs1 rs2
        else if f3 = 5#3 then .op .srl rd rs1 rs2
        else if f3 = 6#3 then .op .or rd rs1 rs2
        else .op .and rd rs1 rs2)
     else if f7 = 0b0100000#7 then
       (if f3 = 0#3 then .op .sub rd rs1 rs2
        else if f3 = 5#3 then .op .sra rd rs1 rs2
        else .illegal)
     else .illegal)
  else if opc = 0b0001111#7 then (if f3 = 0#3 then .fence else .illegal)
  else .illegal

/-- An integer operation: the shifts by the low five bits of `b`. -/
def alu (op : AluOp) (a b : BitVec 32) : BitVec 32 :=
  match op with
  | .add => a + b
  | .sub => a - b
  | .sll => a <<< (b.extractLsb 4 0)
  | .slt => if a.slt b then 1 else 0
  | .sltu => if a.ult b then 1 else 0
  | .xor => a ^^^ b
  | .srl => a >>> (b.extractLsb 4 0)
  | .sra => a.sshiftRight (b.extractLsb 4 0).toNat
  | .or => a ||| b
  | .and => a &&& b

/-- A branch condition. -/
def brTaken (op : BrOp) (a b : BitVec 32) : Bool :=
  match op with
  | .beq => a == b
  | .bne => a != b
  | .blt => a.slt b
  | .bge => !(a.slt b)
  | .bltu => a.ult b
  | .bgeu => !(a.ult b)

/-- An access at `a` of width `wd` is misaligned (rule 3). -/
def misaligned (wd : Width) (a : BitVec 32) : Bool :=
  match wd with
  | .w => a.extractLsb 1 0 != 0
  | .h => a.getLsbD 0
  | .b => false

/-- The value a load of width `wd` at `a` reads from the response word `d`: the lane its address
selects (picorv32.v:411-432), sign- or zero-extended. -/
def loadVal (wd : Width) (unsigned : Bool) (a d : BitVec 32) : BitVec 32 :=
  match wd with
  | .w => d
  | .h =>
    let v : BitVec 16 := if a.getLsbD 1 then d.extractLsb 31 16 else d.extractLsb 15 0
    if unsigned then v.zeroExtend 32 else v.signExtend 32
  | .b =>
    let v : BitVec 8 := (d >>> ((a.extractLsb 1 0).toNat * 8)).extractLsb 7 0
    if unsigned then v.zeroExtend 32 else v.signExtend 32

/-- The strobes of a store of width `wd` at `a` (picorv32.v:414, 419, 427). -/
def strobes (wd : Width) (a : BitVec 32) : BitVec 4 :=
  match wd with
  | .w => 0b1111#4
  | .h => if a.getLsbD 1 then 0b1100#4 else 0b0011#4
  | .b => 0b0001#4 <<< (a.extractLsb 1 0)

/-- 0xFF in each byte lane whose strobe bit is set, 0 in the others. -/
def strobeMask (m : BitVec 4) : BitVec 32 :=
  (if m.getLsbD 3 then 0xFF#8 else 0) ++ (if m.getLsbD 2 then 0xFF#8 else 0)
    ++ (if m.getLsbD 1 then 0xFF#8 else 0) ++ (if m.getLsbD 0 then 0xFF#8 else 0)

/-- The data of a store of width `wd` at `a` of the value `v`: PicoRV32 drives the value on every
lane it can go to (the word; the halfword twice; the byte four times; picorv32.v:413, 418, 426),
and the strobes select the lanes written. The record keeps the strobed lanes, 0 in the others. -/
def lanes (wd : Width) (a v : BitVec 32) : BitVec 32 :=
  let drive : BitVec 32 := match wd with
    | .w => v
    | .h => v.extractLsb 15 0 ++ v.extractLsb 15 0
    | .b => v.extractLsb 7 0 ++ v.extractLsb 7 0 ++ v.extractLsb 7 0 ++ v.extractLsb 7 0
  drive &&& strobeMask (strobes wd a)

/-- What an instruction does, in RISC-V's terms, before the bus. -/
inductive Effect where
  /-- write `v` to `rd` (none for x0) and go on at pc + 4 -/
  | next (rd : BitVec 5) (v : BitVec 32)
  /-- write `v` to `rd` and jump to `t` -/
  | jump (rd : BitVec 5) (v t : BitVec 32)
  /-- a branch, taken or not, to `t` -/
  | branch (taken : Bool) (t : BitVec 32)
  | load (wd : Width) (unsigned : Bool) (rd : BitVec 5) (a : BitVec 32)
  | store (wd : Width) (a v : BitVec 32)
  | illegal

/-- An instruction at `pc` on the registers `x` (RISC-V's semantics). -/
def effect (i : Instr) (pc : BitVec 32) (x : Regs) : Effect :=
  match i with
  | .lui rd imm => .next rd imm
  | .auipc rd imm => .next rd (pc + imm)
  | .jal rd off => .jump rd (pc + 4) (pc + off)
  | .jalr rd rs1 off => .jump rd (pc + 4) ((getX x rs1 + off) &&& ~~~(1#32))
  | .branch op rs1 rs2 off => .branch (brTaken op (getX x rs1) (getX x rs2)) (pc + off)
  | .load wd u rd rs1 off => .load wd u rd (getX x rs1 + off)
  | .store wd rs1 rs2 off => .store wd (getX x rs1 + off) (getX x rs2)
  | .opimm op rd rs1 imm => .next rd (alu op (getX x rs1) imm)
  | .op op rd rs1 rs2 => .next rd (alu op (getX x rs1) (getX x rs2))
  | .fence => .next 0 0
  | .illegal => .illegal

/-! ## The state and the step -/

/-- `tw`: a word whose low two bits are not 11 is kept as its low half (rule 6). -/
def tw (x : BitVec 32) : BitVec 32 :=
  if x.extractLsb 1 0 == 0b11#2 then x else (x.extractLsb 15 0).zeroExtend 32

/-- Where the hart is: before its first fetch, running, or stopped by a trap. -/
inductive Status where
  | reset | run | halt
  deriving DecidableEq, Repr

/-- The reference's state: the next instruction's pc and word (already fetched, as PicoRV32
prefetches it; `tw`), the registers and the memory. -/
structure State where
  status : Status
  pc     : BitVec 32
  w      : BitVec 32
  x      : Regs
  mem    : LIFT.Mem

/-- A target is misaligned (rule 4). -/
def misTarget (t : BitVec 32) : Bool := t.extractLsb 1 0 != 0

/-- The step from a running state: the instruction `s.w` at `s.pc`, its record (rule 5) and the
next state. A trap retires with trap = 1 and halts (rules 2 to 4). -/
def exec (s : State) : State × List Tx :=
  let pc := s.pc
  let w := s.w
  match effect (decode w) pc s.x with
  | .next rd v =>
    let (d, m) := issue (fetch (pc + 4)) s.mem
    ({ s with pc := pc + 4, w := tw d, x := setX s.x rd v, mem := m },
     [.bus (fetch (pc + 4)) d, .commit pc w false])
  | .jump rd v t =>
    let (d, m) := issue (fetch t) s.mem
    if misTarget t then ({ s with status := .halt, mem := m }, [.commit pc w true, .bus (fetch t) d])
    else ({ s with pc := t, w := tw d, x := setX s.x rd v, mem := m }, [.bus (fetch t) d, .commit pc w false])
  | .branch taken t =>
    let (d1, m1) := issue (fetch (pc + 4)) s.mem
    if !taken then ({ s with pc := pc + 4, w := tw d1, mem := m1 }, [.bus (fetch (pc + 4)) d1, .commit pc w false])
    else
      let (d2, m2) := issue (fetch t) m1
      if misTarget t then
        ({ s with status := .halt, mem := m2 }, [.bus (fetch (pc + 4)) d1, .commit pc w true, .bus (fetch t) d2])
      else ({ s with pc := t, w := tw d2, mem := m2 },
            [.bus (fetch (pc + 4)) d1, .bus (fetch t) d2, .commit pc w false])
  | .load wd u rd a =>
    let (d1, m1) := issue (fetch (pc + 4)) s.mem
    if misaligned wd a then ({ s with status := .halt, mem := m1 }, [.bus (fetch (pc + 4)) d1, .commit pc w true])
    else
      let q : Req := ⟨false, wordAddr a, 0, 0⟩
      let (d2, m2) := issue q m1
      ({ s with pc := pc + 4, w := tw d1, x := setX s.x rd (loadVal wd u a d2), mem := m2 },
       [.bus (fetch (pc + 4)) d1, .bus q d2, .commit pc w false])
  | .store wd a v =>
    let (d1, m1) := issue (fetch (pc + 4)) s.mem
    if misaligned wd a then ({ s with status := .halt, mem := m1 }, [.bus (fetch (pc + 4)) d1, .commit pc w true])
    else
      let q : Req := ⟨false, wordAddr a, strobes wd a, lanes wd a v⟩
      let (d2, m2) := issue q m1
      ({ s with pc := pc + 4, w := tw d1, mem := m2 }, [.bus (fetch (pc + 4)) d1, .bus q d2, .commit pc w false])
  | .illegal =>
    let (d, m) := issue (fetch (pc + 4)) s.mem
    ({ s with status := .halt, mem := m }, [.commit pc w true, .bus (fetch (pc + 4)) d])

/-- One step and its record: the reset fetch (rule 7), one instruction, or nothing once halted. -/
def next (s : State) : State × List Tx :=
  match s.status with
  | .reset =>
    let (d, m) := issue (fetch pico.resetPc) s.mem
    ({ s with status := .run, pc := pico.resetPc, w := tw d, mem := m }, [.bus (fetch pico.resetPc) d])
  | .run => exec s
  | .halt => (s, [])

/-- The record of the step from `s`. -/
def txs (s : State) : List Tx := (next s).2

/-! ## The program image -/

/-- The byte a program image puts at address `k`: that of the last segment covering it (its file
byte, or 0 past the file's bytes), or 0. -/
def imageByte (img : HDLProof.Run.Image) (k : Nat) : BitVec 8 :=
  let say (acc : Option UInt8) (seg : HDLProof.Run.Segment) : Option UInt8 :=
    if seg.addr ≤ k ∧ k < seg.addr + seg.memsz then
      some (if h : k - seg.addr < seg.bytes.size then seg.bytes[k - seg.addr] else 0)
    else acc
  ((img.segments.foldl say none).getD 0).toBitVec

/-- The start: before the first fetch, the registers 0 (rule 8), the memory the image's. The
program's exit device (`tohost`) is not used: a program ends by trapping (EBREAK, ECALL). -/
def start (img : HDLProof.Run.Image) (_tohost : Option Nat) : State :=
  { status := .reset, pc := 0, w := 0, x := Vector.replicate 31 0, mem := imageByte img }

/-! ## The reference and its engine -/

/-- **The `pico` profile's reference**: one step is `next`; the run ends when the hart halts. -/
def ref : IsaRef State where
  start := start
  step s := some (next s).1
  done s := s.status == .halt

/-- The record of the first `n` steps from the image: `txs` of each step taken, in order. -/
def trace (img : HDLProof.Run.Image) (n : Nat) : List Tx :=
  ref.trace txs (ref.start img none) n

/-- The commit-log line of a step: the retirement it records, in Spike's form (core 0, pc,
instruction word), with ` trap` for a trapping one. -/
def commitLine (s _s' : State) : Option String :=
  (txs s).findSome? fun
    | .commit pc insn trap =>
      let hex (n : Nat) : String :=
        let d := String.ofList (Nat.toDigits 16 n)
        String.ofList (List.replicate (8 - d.length) '0') ++ d
      some s!"core   0: 3 0x{hex pc.toNat} (0x{hex insn.toNat}){if trap then " trap" else ""}"
    | _ => none

/-- The reference as an engine (`lift_run profile:pico`). -/
def engine : IsaEngine State State :=
  IsaEngine.ofStep "pico" start (fun s => some (next s).1) (fun s => s.status == .halt) id commitLine

/-- The engine has the contract, with no invariant. -/
theorem engine_sound : engine.SoundWith ref (fun _ => True) :=
  IsaEngine.ofStep_sound _ _ _ _ _ _ ref _ (fun _ _ => rfl)
    (fun _ _ => ⟨fun _ _ => trivial, rfl⟩) (fun _ => rfl)

/-! ## The memory answers every request -/

/-- The bus requests of a record, in order. -/
def reqs : List Tx → List Req
  | [] => []
  | .bus q _ :: l => q :: reqs l
  | .commit .. :: l => reqs l

/-- The memory after the requests `qs`, from `m`. -/
def applyAll (m : LIFT.Mem) (qs : List Req) : LIFT.Mem := qs.foldl applyReq m

/-- Every bus response of a record is the memory's answer, from `m`: the word at the request's
address after the earlier requests' writes. -/
def MemOK : LIFT.Mem → List Tx → Prop
  | _, [] => True
  | m, .bus q d :: l => d = rd32 m q.addr ∧ MemOK (applyReq m q) l
  | m, .commit .. :: l => MemOK m l

theorem reqs_append : ∀ (l1 l2 : List Tx), reqs (l1 ++ l2) = reqs l1 ++ reqs l2
  | [], _ => rfl
  | .bus q _ :: l, l2 => by simp [reqs, reqs_append l l2]
  | .commit .. :: l, l2 => by simp [reqs, reqs_append l l2]

theorem memOK_append : ∀ (m : LIFT.Mem) (l1 l2 : List Tx),
    MemOK m (l1 ++ l2) ↔ MemOK m l1 ∧ MemOK (applyAll m (reqs l1)) l2
  | _, [], _ => by simp [MemOK, applyAll, reqs]
  | m, .bus q d :: l, l2 => by
    simp only [List.cons_append, MemOK, reqs, applyAll, List.foldl_cons]
    rw [memOK_append (applyReq m q) l l2]
    simp only [applyAll, and_assoc]
  | m, .commit .. :: l, l2 => by
    simp only [List.cons_append, MemOK, reqs]
    exact memOK_append m l l2

/-- One instruction's record is answered by the memory of the state it starts from, and it
leaves the memory its requests' writes give. -/
theorem exec_mem (s : State) :
    MemOK s.mem (exec s).2 ∧ (exec s).1.mem = applyAll s.mem (reqs (exec s).2) := by
  simp only [exec]
  generalize effect (decode s.w) s.pc s.x = e
  cases e with
  | next rd v => simp [issue, MemOK, reqs, applyAll]
  | jump rd v t => by_cases h : misTarget t <;> simp [h, issue, MemOK, reqs, applyAll]
  | branch taken t =>
    cases taken <;> by_cases h : misTarget t <;> simp [h, issue, MemOK, reqs, applyAll]
  | load wd u rd a => by_cases h : misaligned wd a <;> simp [h, issue, MemOK, reqs, applyAll]
  | store wd a v => by_cases h : misaligned wd a <;> simp [h, issue, MemOK, reqs, applyAll]
  | illegal => simp [issue, MemOK, reqs, applyAll]

/-- One step's record is answered by the memory of the state it starts from, and the step leaves
the memory its requests' writes give. -/
theorem next_mem (s : State) :
    MemOK s.mem (txs s) ∧ (next s).1.mem = applyAll s.mem (reqs (txs s)) := by
  unfold txs next
  split
  · simp [issue, MemOK, reqs, applyAll]
  · exact exec_mem s
  · simp [MemOK, reqs, applyAll]

/-- **The memory answers every request**: in the record of any number of steps from a program
image, every bus response is the image's word at the request's address after the earlier
requests' writes (a store's response is the word before it). -/
theorem trace_mem (img : HDLProof.Run.Image) (n : Nat) : MemOK (imageByte img) (trace img n) := by
  have h := IsaRef.trace_induct ref txs
    (fun s l => MemOK (imageByte img) l ∧ s.mem = applyAll (imageByte img) (reqs l))
    (r0 := ref.start img none) ⟨trivial, rfl⟩ (fun s l ⟨hm, hs⟩ _ s' hst => by
      have hs' : s' = (next s).1 := (Option.some.inj hst).symm
      obtain ⟨h1, h2⟩ := next_mem s
      refine ⟨(memOK_append _ _ _).mpr ⟨hm, ?_⟩, ?_⟩
      · rw [← hs]; exact h1
      · rw [hs', h2, hs, reqs_append]; exact (List.foldl_append ..).symm) n
  exact h.1

/-- The profile's rules are the `pico` profile's: traps halt, misaligned accesses trap, no
extension beyond RV32I, reset at 0. -/
theorem profile_pico :
    pico.trap = .haltOnTrap ∧ pico.misaligned = .trap ∧
      pico.ext = { m := false, c := false, zicsr := false, zicntr := false, zifencei := false } ∧
      pico.resetPc = 0 :=
  ⟨rfl, rfl, rfl, rfl⟩

end LIFTRVSail.Pico
