/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: one step, the fast path and the slow path, and the run loop

RV32's `Fast_Engine/Step.lean` at RV64. One step of `Fast_Engine` is one step of the RV64 `RV64_Arch_Model`'s driver
(`RV64_Arch_Model.driverStep`: Sail's `try_step`, then `tick_clock` every second step). The driver step is total, so a
step always gives the next state: from the fast path (`next`) or from the slow path (`nextS`).

**The fast path** runs RV64I (without SYSTEM), its word forms, LD, LWU, SD, M and its word forms, and FENCE, on
machine words, when the instruction cannot trap. It is taken when all of these hold:
- no interrupt can be taken (`noIrq`: no pending enabled interrupt, or Machine mode with `mstatus.MIE` off: Sail's
  `getPendingSet` then gives none);
- the pc is 4-aligned, and its translation for a fetch (Bare, or a hit of the software TLB for fetch:
  `Fast_Engine/Tlb.lean`) is a plain RAM address (`ramOK`: in RAM, outside the HTIF window), so the fetch reads RAM;
  both parcels of the word are in that page;
- `fastDecode` knows the word;
- the instruction cannot trap: a load's or store's translation (Bare, or a hit for read or for write) is an aligned
  plain RAM access; a jump or taken branch lands on a 4-aligned address, or C is on (misa.C).

A hit of the software TLB is a hit of Sail's TLB that passes Sail's permission check and needs no A/D update, so
Sail's translation gives the same address and leaves the machine (its TLB) unchanged. Then the step is the
instruction, Sail's `minstret` update and, every second step, the clock tick (`mcycle`, `mtime`, `mip.MTI`), as
`RV64_Arch_Model` does them (`fin`). The word forms sign-extend their 32-bit results; DIV, DIVU, REM, REMU and their word
forms give RISC-V's results for a zero divisor and for the signed overflow.

**The slow path** is everything else: A, C, CSR and system instructions, FENCE.I, traps, interrupts, page walks and
TLB misses, accesses to the CLINT, HTIF and ROM, misaligned and faulting accesses, illegal words. It converts the
state to `RV64_Arch_Model`'s (`view`), runs `RV64_Arch_Model.driverStep`, and converts the result back (`ofArch`, with the
memory at and above 2^32 kept from the state before: nothing writes there). `RV64_Arch_Model`'s memory is a function, so
the pages are brought up to date from it only at the bytes the step can write (`footprint`: the bytes the program
runner's page-table fold writes, `Run.fold`: a retired store's or SC's `[pa, pa + w)` at its translation for a write
on the machine after the fetch, an AMO's at its `ReadWrite` translation), with RV32's `copyBack` (bytes at and above
2^32 dropped). `footprint` is the text of the bridge's `foldFoot` (`Sail_Bridge/Fold.lean`), so the later proof can
use its frame lemma as it is.

**The run loop** `loop` takes the state's fields as its arguments, so every step of the fast path is a jump back to
the loop's start, with no allocation. `runN` is the same loop over the record `M`, for the proofs.

Nothing is proved here yet: the engine is tested against `RV64_Arch_Model` and Sail (`tests/rv64_riscv_tests.sh` with
`ENGINE=fast`).
-/
import LIFTRV64Sail.Fast_Engine.Mem
import LIFTRV64Sail.Fast_Engine.Decode
import LIFTRV64Sail.Run
import LIFT.Engine
import LIFT.ISemCompile

namespace LIFTRV64Sail.Fast_Engine

open LIFTRV LIFTRV32Sail.Fast_Engine

/-- The result of a step on the state's fields: the next state, from the fast path (`next`) or the slow path
(`nextS`). -/
inductive R where
  | next (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K)
  | nextS (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K)

/-! ## Arithmetic on machine words -/

/-- A 32-bit value sign-extended to 64 bits (the immediates, and the word forms' results). -/
@[inline] def sx (v : UInt32) : UInt64 := v.toInt32.toInt64.toUInt64
/-- A byte, sign-extended. -/
@[inline] def sext8 (v : UInt8) : UInt64 := v.toInt8.toInt64.toUInt64
/-- A half-word, sign-extended. -/
@[inline] def sext16 (v : UInt16) : UInt64 := v.toInt16.toInt64.toUInt64
/-- Signed less-than. -/
@[inline] def slt64 (a b : UInt64) : Bool := a.toInt64 < b.toInt64
/-- Arithmetic shift right by the low 6 bits of `s`. -/
@[inline] def sra64 (a s : UInt64) : UInt64 := (a.toInt64 >>> (s &&& 63).toInt64).toUInt64
/-- Arithmetic shift right of a word by the low 5 bits of `s`. -/
@[inline] def sra32 (a s : UInt32) : UInt32 := (a.toInt32 >>> (s &&& 31).toInt32).toUInt32
/-- The high double word of the signed product (`ISem`'s `mulhss`), on machine words: the compiler's `W64.mulhss`
(the four products of the 32-bit halves; before, the `BitVec` product, a multiplication of naturals of up to 128
bits). -/
@[inline] def mulh64 (a b : UInt64) : UInt64 := LIFT.ISem.W64.mulhss a b
/-- The high double word of the signed × unsigned product (`ISem`'s `mulhsu`), on machine words (`W64.mulhsu`). -/
@[inline] def mulhsu64 (a b : UInt64) : UInt64 := LIFT.ISem.W64.mulhsu a b
/-- The high double word of the unsigned product (`ISem`'s `mulhuu`), on machine words (`W64.mulhuu`). -/
@[inline] def mulhu64 (a b : UInt64) : UInt64 := LIFT.ISem.W64.mulhuu a b
/-- Signed division: by zero -1; -2^63 / -1 is -2^63. -/
@[inline] def div64 (a b : UInt64) : UInt64 :=
  if b == 0 then 0xFFFFFFFFFFFFFFFF else (a.toInt64 / b.toInt64).toUInt64
/-- Unsigned division: by zero all ones. -/
@[inline] def divu64 (a b : UInt64) : UInt64 := if b == 0 then 0xFFFFFFFFFFFFFFFF else a / b
/-- Signed remainder (its sign is the dividend's): by zero the dividend; -2^63 rem -1 is 0. -/
@[inline] def rem64 (a b : UInt64) : UInt64 := if b == 0 then a else (a.toInt64 % b.toInt64).toUInt64
/-- Unsigned remainder: by zero the dividend. -/
@[inline] def remu64 (a b : UInt64) : UInt64 := if b == 0 then a else a % b
/-- Signed division of words: by zero -1; -2^31 / -1 is -2^31. -/
@[inline] def div32 (a b : UInt32) : UInt32 := if b == 0 then 0xFFFFFFFF else (a.toInt32 / b.toInt32).toUInt32
/-- Unsigned division of words: by zero all ones. -/
@[inline] def divu32 (a b : UInt32) : UInt32 := if b == 0 then 0xFFFFFFFF else a / b
/-- Signed remainder of words: by zero the dividend. -/
@[inline] def rem32 (a b : UInt32) : UInt32 := if b == 0 then a else (a.toInt32 % b.toInt32).toUInt32
/-- Unsigned remainder of words: by zero the dividend. -/
@[inline] def remu32 (a b : UInt32) : UInt32 := if b == 0 then a else a % b

/-! ## The guards -/

/-- No interrupt can be taken: no pending enabled interrupt (then neither Machine's nor Supervisor's pending set is
nonzero), or Machine mode with `mstatus.MIE` off. -/
@[inline] def noIrq (mip : UInt64) (h : Hot) : Bool := mip &&& h.mie == 0 || h.irqOff

/-- A jump to `t` cannot fault: `t` is 4-aligned, or C is on (misa.C). Bit 0 of `t` is 0 here. -/
@[inline] def jumpOK (h : Hot) (t : UInt64) : Bool := t &&& 2 == 0 || h.misaC

/-! ## The slow path -/

/-- **The bytes an instruction may write**, as the runner's page-table fold (`Run.fold`) computes them on the machine
`m`: a store's or SC's `[pa, pa + w)` at its translation for a write, an AMO's at its `ReadWrite` translation (the
bridge's `footOf`, `Sail_Bridge/Fold.lean`, word for word). -/
def footOf (m : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.Instr) : Option (Nat × Nat) :=
  match LIFTRV64Sail.Run.memOf m i with
  | some (va, some (_, wd)) =>
    some ((match RV64_Arch_Model.xlatPA m (BitVec.ofNat 64 va) (LIFTRV64Sail.Run.accOf i) with
      | .Ok pa => pa.toNat | .Err _ => va), wd)
  | some (va, none) =>
    match i with
    | .AMO _ _ _ _ _ wd _ =>
      some ((match RV64_Arch_Model.xlatPA m (BitVec.ofNat 64 va) .ReadWrite with | .Ok pa => pa.toNat | .Err _ => va), wd)
    | _ => none
  | none => none

/-- **The bytes a step can write** (the bridge's `foldFoot`, word for word): after the step from `m` with result
`st`, a retired instruction's (`footOf`), on the machine after the fetch, the instruction decoded from the step's
word as the fold decodes it. -/
def footprint (m : RV64_Arch_Model.Machine) (st : RV64_Arch_Model.Step) : Option (Nat × Nat) :=
  match st with
  | .Step_Execute .Retire_Success w =>
    let rvc := w.toNat < 0x10000 && w.toNat &&& 3 != 3
    let i := if rvc then RV64_Arch_Model.ext_decode_compressed (w.extractLsb 15 0) else RV64_Arch_Model.ext_decode m w
    footOf (RV64_Arch_Model.fetch m).2 i
  | _ => none

/-- The addresses of a footprint: `[pa, pa + w)`, or none. -/
def footList : Option (Nat × Nat) → List Nat
  | some (pa, wd) => (List.range wd).map (pa + ·)
  | none => []

/-- Write the copied bytes into the pages (addresses at or above 2^32 are dropped). RV32's `copyBack`. -/
def copyBack (pages : Pages) (ws : List (Nat × UInt8)) : Pages :=
  ws.foldl (fun p (a, b) => if a < 2 ^ 32 then wr8 p a.toUInt32 b else p) pages

/-- The state after `RV64_Arch_Model`'s step (its pages left empty), and the bytes to copy into the pages. -/
structure SlowOut where
  m      : M
  writes : List (Nat × UInt8)

/-- `RV64_Arch_Model`'s driver step on the view of `m`, back to the state with the memory at and above 2^32 of `m`. Not
inlined: when it returns, `RV64_Arch_Model`'s state (whose memory reads the pages) is gone, so the pages are no longer
shared and `copyBack` changes them in place. -/
@[noinline] def slowA (m : M) : SlowOut :=
  let (a, n) := view m
  let (st, a', n') := RV64_Arch_Model.driverStep a n
  { m := ofArch #[] m.k.a.mem a' n',
    writes := (footList (footprint a st)).map fun addr => (addr, ⟨a'.mem addr⟩) }

/-- The slow path: `RV64_Arch_Model`'s step, then the copy-back. -/
@[noinline] def slowF (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) : R :=
  let o := slowA ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  let m := o.m
  .nextS m.pc m.x (copyBack pages o.writes) m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k

/-! ## The fast path -/

/-- The end of a step that retired an instruction on the fast path: Sail's `minstret` update (`minstret_increment`
is `should_inc_minstret`), then the driver's clock: every second step, `tick_clock` (`mcycle` when
`should_inc_mcycle`, `mtime`, and `mip.MTI := mtimecmp ≤ mtime`). -/
@[inline] def fin (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (cnt : Bool)
    (k : K) : R :=
  let h := k.hot
  let minstret := if h.mincB then minstret + 1 else minstret
  if cnt then
    let mcycle := if h.mcycB then mcycle + 1 else mcycle
    let mtime := mtime + 1
    let mip := if h.mtimecmp ≤ mtime then mip ||| 0x80 else mip &&& 0xFFFFFFFFFFFFFF7F
    .next pc x pages minstret mcycle mtime mip h.mincB false k
  else .next pc x pages minstret mcycle mtime mip h.mincB true k

/-- One step on the state's fields, with the guards, the decoder and the arms reading the fields of `K.hot` from
`kd` and everything else (the end of a step, the slow path) from `k`. `stepF` is it at `kd = k`; the loops folded
to Bare translation and the profile's `misa` (`Profile_Fold.lean`) call it with `kd` a copy of `k` whose
translation flags and misa bits are literals, so the compiler drops the tests that read them. -/
@[inline] def stepFK (kd : K) (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) : R :=
  let h := kd.hot
  if noIrq mip h && pc &&& 3 == 0 then
    let ppc := xlF h pages pc
    if ramOK h ppc 3 then
      let nx := pc + 4
      let r (v : UInt64) (rd : Reg) : R := fin nx (rset x rd v) pages minstret mcycle mtime mip cnt k
      let go (t : UInt64) : R :=
        if jumpOK h t then fin t x pages minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      match fastDecode (rd32 pages ppc.toUInt32) h.misaM with
      | .lui rd imm => r (sx imm) rd
      | .auipc rd imm => r (pc + sx imm) rd
      | .jal rd imm =>
        let t := pc + sx imm
        if jumpOK h t then fin t (rset x rd nx) pages minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .jalr rd rs1 imm =>
        let t := (rget x rs1 + sx imm) &&& 0xFFFFFFFFFFFFFFFE
        if jumpOK h t then fin t (rset x rd nx) pages minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .beq a b imm => if rget x a == rget x b then go (pc + sx imm) else fin nx x pages minstret mcycle mtime mip cnt k
      | .bne a b imm => if rget x a != rget x b then go (pc + sx imm) else fin nx x pages minstret mcycle mtime mip cnt k
      | .blt a b imm => if slt64 (rget x a) (rget x b) then go (pc + sx imm) else fin nx x pages minstret mcycle mtime mip cnt k
      | .bge a b imm => if slt64 (rget x a) (rget x b) then fin nx x pages minstret mcycle mtime mip cnt k else go (pc + sx imm)
      | .bltu a b imm => if rget x a < rget x b then go (pc + sx imm) else fin nx x pages minstret mcycle mtime mip cnt k
      | .bgeu a b imm => if rget x a < rget x b then fin nx x pages minstret mcycle mtime mip cnt k else go (pc + sx imm)
      | .lb rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 0 then r (sext8 (rd8 pages pa.toUInt32)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .lh rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 1 then r (sext16 (rd16 pages pa.toUInt32)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .lw rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 3 then r (sx (rd32 pages pa.toUInt32)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .ld rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 7 then r (rd64 pages pa.toUInt32) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .lbu rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 0 then r (rd8 pages pa.toUInt32).toUInt64 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .lhu rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 1 then r (rd16 pages pa.toUInt32).toUInt64 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .lwu rd a imm =>
        let pa := xlR h pages (rget x a + sx imm)
        if ramOK h pa 3 then r (rd32 pages pa.toUInt32).toUInt64 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .sb a b imm =>
        let pa := xlW h pages (rget x a + sx imm)
        if ramOK h pa 0 then fin nx x (wr8 pages pa.toUInt32 (rget x b).toUInt8) minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .sh a b imm =>
        let pa := xlW h pages (rget x a + sx imm)
        if ramOK h pa 1 then fin nx x (wr16 pages pa.toUInt32 (rget x b).toUInt32) minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .sw a b imm =>
        let pa := xlW h pages (rget x a + sx imm)
        if ramOK h pa 3 then fin nx x (wr32 pages pa.toUInt32 (rget x b).toUInt32) minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .sd a b imm =>
        let pa := xlW h pages (rget x a + sx imm)
        if ramOK h pa 7 then fin nx x (wr64 pages pa.toUInt32 (rget x b)) minstret mcycle mtime mip cnt k
        else slowF pc x pages minstret mcycle mtime mip minc cnt k
      | .addi rd a imm => r (rget x a + sx imm) rd
      | .slti rd a imm => r (if slt64 (rget x a) (sx imm) then 1 else 0) rd
      | .sltiu rd a imm => r (if rget x a < sx imm then 1 else 0) rd
      | .xori rd a imm => r (rget x a ^^^ sx imm) rd
      | .ori rd a imm => r (rget x a ||| sx imm) rd
      | .andi rd a imm => r (rget x a &&& sx imm) rd
      | .slli rd a sh => r (rget x a <<< sh.toUInt64) rd
      | .srli rd a sh => r (rget x a >>> sh.toUInt64) rd
      | .srai rd a sh => r (sra64 (rget x a) sh.toUInt64) rd
      | .add rd a b => r (rget x a + rget x b) rd
      | .sub rd a b => r (rget x a - rget x b) rd
      | .sll rd a b => r (rget x a <<< rget x b) rd
      | .slt rd a b => r (if slt64 (rget x a) (rget x b) then 1 else 0) rd
      | .sltu rd a b => r (if rget x a < rget x b then 1 else 0) rd
      | .xor rd a b => r (rget x a ^^^ rget x b) rd
      | .srl rd a b => r (rget x a >>> rget x b) rd
      | .sra rd a b => r (sra64 (rget x a) (rget x b)) rd
      | .or rd a b => r (rget x a ||| rget x b) rd
      | .and rd a b => r (rget x a &&& rget x b) rd
      | .addiw rd a imm => r (sx ((rget x a).toUInt32 + imm)) rd
      | .slliw rd a sh => r (sx ((rget x a).toUInt32 <<< sh)) rd
      | .srliw rd a sh => r (sx ((rget x a).toUInt32 >>> sh)) rd
      | .sraiw rd a sh => r (sx (sra32 (rget x a).toUInt32 sh)) rd
      | .addw rd a b => r (sx ((rget x a).toUInt32 + (rget x b).toUInt32)) rd
      | .subw rd a b => r (sx ((rget x a).toUInt32 - (rget x b).toUInt32)) rd
      | .sllw rd a b => r (sx ((rget x a).toUInt32 <<< (rget x b).toUInt32)) rd
      | .srlw rd a b => r (sx ((rget x a).toUInt32 >>> (rget x b).toUInt32)) rd
      | .sraw rd a b => r (sx (sra32 (rget x a).toUInt32 (rget x b).toUInt32)) rd
      | .mul rd a b => r (rget x a * rget x b) rd
      | .mulh rd a b => r (mulh64 (rget x a) (rget x b)) rd
      | .mulhsu rd a b => r (mulhsu64 (rget x a) (rget x b)) rd
      | .mulhu rd a b => r (mulhu64 (rget x a) (rget x b)) rd
      | .div rd a b => r (div64 (rget x a) (rget x b)) rd
      | .divu rd a b => r (divu64 (rget x a) (rget x b)) rd
      | .rem rd a b => r (rem64 (rget x a) (rget x b)) rd
      | .remu rd a b => r (remu64 (rget x a) (rget x b)) rd
      | .mulw rd a b => r (sx ((rget x a).toUInt32 * (rget x b).toUInt32)) rd
      | .divw rd a b => r (sx (div32 (rget x a).toUInt32 (rget x b).toUInt32)) rd
      | .divuw rd a b => r (sx (divu32 (rget x a).toUInt32 (rget x b).toUInt32)) rd
      | .remw rd a b => r (sx (rem32 (rget x a).toUInt32 (rget x b).toUInt32)) rd
      | .remuw rd a b => r (sx (remu32 (rget x a).toUInt32 (rget x b).toUInt32)) rd
      | .fence => fin nx x pages minstret mcycle mtime mip cnt k
      | .slow => slowF pc x pages minstret mcycle mtime mip minc cnt k
    else slowF pc x pages minstret mcycle mtime mip minc cnt k
  else slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- One step on the state's fields. -/
@[inline] def stepF (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) : R :=
  stepFK k pc x pages minstret mcycle mtime mip minc cnt k

/-! ## The step and the run, on the record -/

/-- One step (total, as `RV64_Arch_Model.driverStep` is). -/
def step (m : M) : M :=
  match stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k => ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k => ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩

/-- Why a run stopped: LIFT's stop reasons, shared by every engine (`LIFT/Engine.lean`). Here `done` is HTIF
reporting the end (Sail's `htif_done`) and `fuel` the step budget run out; RV64's driver step is total, so a run
never stops as `unsupported`. -/
abbrev Stop := LIFT.Stop

/-- At most `n` steps, as the driver loop runs them: stop when HTIF is done. Returns the state and the number of
steps left. -/
def runN : Nat → M → M × Stop × Nat
  | 0, m => (m, .fuel, 0)
  | n + 1, m => if m.k.hot.done then (m, .done, n + 1) else runN n (step m)

/-- `runN` with the state's fields as the loop's arguments: the simulator's loop. -/
def loop (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) :
    Nat → M × Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loop pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => loop pc x pages minstret mcycle mtime mip minc cnt k n

/-- `loop` from a record. -/
@[noinline] def run (m : M) (n : Nat) : M × Stop × Nat :=
  loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path (`lift_run64 stats`). -/
def loopStats (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool)
    (k : K) (slow : Nat) : Nat → M × Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1, slow)
    else match stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k =>
        loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        loopStats pc x pages minstret mcycle mtime mip minc cnt k (slow + 1) n

/-- `loopStats` from a record. -/
@[noinline] def runStats (m : M) (n : Nat) : M × Stop × Nat × Nat :=
  loopStats m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRV64Sail.Fast_Engine
