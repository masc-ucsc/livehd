/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine`: one step, the fast path and the slow path, and the run loop

One step of `Fast_Engine` is one step of `RV32_Arch_Model`'s driver (`RV32_Arch_Model.driverStep`: Sail's `try_step`, then
`tick_clock` every second step).

**The fast path** runs the base-integer and M instructions that do not trap, on machine words. It
is taken when all of these hold:
- no interrupt can be taken (`noIrq`: no pending enabled interrupt, or Machine mode with
  `mstatus.MIE` off);
- the pc is 4-aligned, in RAM and outside the HTIF window, so the fetch reads RAM;
- `fastDecode` knows the instruction;
- the instruction cannot trap: a load or store is aligned, in RAM and outside the HTIF window; a
  jump or taken branch lands on a 4-aligned address, or C is on (`misa.C`).

Then the step is the instruction, Sail's `minstret` update (`minc` is `mcountinhibit.IR` off) and,
every second step, the clock tick (`mcycle`, `mtime`, `mip.MTI`), as `RV32_Arch_Model` does them.

**The slow path** is everything else: CSR instructions, ECALL, EBREAK, MRET, WFI, FENCE.I, traps,
interrupts, accesses to the CLINT, HTIF and ROM, misaligned and faulting accesses, illegal and
compressed instructions (no fast path for C yet), and 32-bit instructions at a pc that is not
4-aligned. It converts the state to `RV32_Arch_Model`'s (`view`), runs `RV32_Arch_Model.driverStep`, and converts the result
back (`ofArch`). `RV32_Arch_Model`'s memory is a function, so the pages are brought up to
date from it only at the bytes the step can write: the bytes of the instruction's store, when it
is a store (`footprint`). The proofs show that no other byte changes.

**The run loop** `loop` takes the state's fields as its arguments, so every step of the fast path
is a jump back to the loop's start, with no allocation. `runN` is the same loop over the record
`M`, for the proofs; `loop_eq_runN` (`Fast_Arch_Proof/ArchFast.lean`) states that they are equal.
-/
import LIFTRV32Sail.Fast_Engine.State
import LIFTRV32Sail.Fast_Engine.Decode
import LIFT.Engine

namespace LIFTRV32Sail.Fast_Engine

open LIFTRV

/-- The result of a step on the state's fields: the next state, from the fast path (`next`) or the
slow path (`nextS`), or `stop` with the state unchanged when `RV32_Arch_Model` stops (a compressed instruction
it did not model before M4's C slice; `RV32_Arch_Model` never stops since, `Fast_Arch_Proof/Frame.lean`). `stop` carries the state back so that the loop holds no reference to the pages
during a step, and a write to them never copies the page table. -/
inductive R where
  | next (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
      (mip : UInt32) (minc cnt : Bool) (k : K)
  | nextS (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
      (mip : UInt32) (minc cnt : Bool) (k : K)
  | stop (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
      (mip : UInt32) (minc cnt : Bool) (k : K)

/-! ## Arithmetic on machine words -/

/-- Signed less-than. -/
@[inline] def slt32 (a b : UInt32) : Bool := a.toInt32 < b.toInt32
/-- Arithmetic shift right by the low 5 bits of `s`. -/
@[inline] def sra32 (a s : UInt32) : UInt32 := (a.toInt32 >>> (s &&& 31).toInt32).toUInt32
/-- The high word of the signed product. -/
@[inline] def mulh32 (a b : UInt32) : UInt32 :=
  ((a.toInt32.toInt64 * b.toInt32.toInt64).toUInt64 >>> 32).toUInt32
/-- The high word of the signed × unsigned product. -/
@[inline] def mulhsu32 (a b : UInt32) : UInt32 :=
  ((a.toInt32.toInt64 * b.toUInt64.toInt64).toUInt64 >>> 32).toUInt32
/-- The high word of the unsigned product. -/
@[inline] def mulhu32 (a b : UInt32) : UInt32 := ((a.toUInt64 * b.toUInt64) >>> 32).toUInt32
/-- Signed division: by zero -1; -2^31 / -1 is -2^31. -/
@[inline] def div32 (a b : UInt32) : UInt32 := if b == 0 then 0xFFFFFFFF else (a.toInt32 / b.toInt32).toUInt32
/-- Unsigned division: by zero all ones. -/
@[inline] def divu32 (a b : UInt32) : UInt32 := if b == 0 then 0xFFFFFFFF else a / b
/-- Signed remainder (its sign is the dividend's): by zero the dividend. -/
@[inline] def rem32 (a b : UInt32) : UInt32 := if b == 0 then a else (a.toInt32 % b.toInt32).toUInt32
/-- Unsigned remainder: by zero the dividend. -/
@[inline] def remu32 (a b : UInt32) : UInt32 := if b == 0 then a else a % b
/-- A byte, sign-extended. -/
@[inline] def sext8 (v : UInt8) : UInt32 := v.toInt8.toInt32.toUInt32
/-- A half-word, sign-extended. -/
@[inline] def sext16 (v : UInt16) : UInt32 := v.toInt16.toInt32.toUInt32

/-! ## The guards -/

/-- No interrupt can be taken: no pending enabled interrupt (`mideleg` is 0), or Machine mode
with `mstatus.MIE` off. -/
@[inline] def noIrq (mip : UInt32) (k : K) : Bool :=
  mip &&& k.mie == 0 || (match k.priv with | .machine => k.mstatus &&& 8 == 0 | _ => false)

/-- A plain RAM access of up to 4 bytes at `a`, aligned to `mask + 1`: aligned, in RAM, outside the
HTIF window (the CLINT and ROM are outside RAM). -/
@[inline] def ramOK (k : K) (a mask : UInt32) : Bool :=
  a &&& mask == 0 && a ≥ 0x80000000 && hOK k a

/-- A jump to `t` cannot fault: `t` is 4-aligned, or C is on (`misa.C`). Bit 0 of `t` is 0 here. -/
@[inline] def jumpOK (k : K) (t : UInt32) : Bool := t &&& 2 == 0 || k.misa &&& 4 != 0

/-! ## The slow path -/

/-- The addresses a step of `RV32_Arch_Model` from `a` can write: the bytes of the store at `a.pc`, when the
instruction there is a store (a 32-bit one, or C.SW or C.SWSP, whose base instruction `expandC` is
a store); else none. -/
def footprint (a : RV32_Arch_Model.Machine) : List Nat :=
  match RV32_Arch_Model.fetch a with
  | .F_Base w =>
    match RV32_Arch_Model.ext_decode a w with
    | .STORE imm _ rs1 width => (List.range width).map ((RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32).toNat + ·)
    | _ => []
  | .F_RVC h =>
    match RV32_Arch_Model.expandC (RV32_Arch_Model.ext_decode_compressed h) with
    | .STORE imm _ rs1 width => (List.range width).map ((RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32).toNat + ·)
    | _ => []
  | _ => []


/-- Write the copied bytes into the pages (addresses at or above 2^32 are dropped). -/
def copyBack (pages : Pages) (ws : List (Nat × UInt8)) : Pages :=
  ws.foldl (fun p (a, b) => if a < 2 ^ 32 then wr8 p a.toUInt32 b else p) pages

/-- The state after `RV32_Arch_Model`'s step (its pages left empty), and the bytes to copy into the pages. -/
structure SlowOut where
  m      : M
  writes : List (Nat × UInt8)

/-- `RV32_Arch_Model`'s step on the view of `m`. Not inlined: when it returns, `RV32_Arch_Model`'s state (whose memory
reads the pages) is gone, so the pages are no longer shared and `copyBack` changes them in place. -/
@[noinline] def slowA (m : M) : Option SlowOut :=
  let (a, n) := view m
  match RV32_Arch_Model.driverStep a n with
  | none => none
  | some (a', n') =>
    some { m := ofArch #[] a' n', writes := (footprint a).map fun addr => (addr, ⟨a'.mem addr⟩) }

/-- The slow path: `RV32_Arch_Model`'s step, then the copy-back. -/
@[noinline] def slowF (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  match slowA ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ with
  | none => .stop pc x pages minstret mcycle mtime mip minc cnt k
  | some o =>
    let m := o.m
    .nextS m.pc m.x (copyBack pages o.writes) m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k

/-! ## The fast path -/

/-- The end of a step that retired an instruction on the fast path: Sail's `minstret` update
(`minstret_increment` is `mcountinhibit.IR` off), then the driver's clock: every second step,
`tick_clock` (`mcycle` unless `mcountinhibit.CY`, `mtime`, and `mip.MTI := mtimecmp ≤ mtime`). -/
@[inline] def fin (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (cnt : Bool) (k : K) : R :=
  let minc := k.mcountinhibit &&& 4 == 0
  let minstret := if minc then minstret + 1 else minstret
  if cnt then
    let mcycle := if k.mcountinhibit &&& 1 == 0 then mcycle + 1 else mcycle
    let mtime := mtime + 1
    let mip := if k.mtimecmp ≤ mtime then mip ||| 0x80 else mip &&& 0xFFFFFF7F
    .next pc x pages minstret mcycle mtime mip minc false k
  else .next pc x pages minstret mcycle mtime mip minc true k

/-- One step on the state's fields, with the decoder and the jump check reading `misa` from `mi` (`kd`, `k`
with `misa := mi`) and everything else from `k`. `stepF` is it at `mi = k.misa`; the loop folded to the profile's
`misa` (`Profile_Fold.lean`) calls it at that value as a literal, which the compiler folds into the decoder and
the jump check (`kd` is read only through its fields, so it is never built). -/
@[inline] def stepFM (mi pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  let kd := k.withMisa mi
  if noIrq mip k && ramOK k pc 3 then
    let nx := pc + 4
    let r (v : UInt32) (rd : Reg) : R := fin nx (rset x rd v) pages minstret mcycle mtime mip cnt k
    let go (t : UInt32) : R :=
      if jumpOK kd t then fin t x pages minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    match fastDecode (rd32 pages pc) (kd.misa &&& 0x1000 != 0) with
    | .lui rd imm => r imm rd
    | .auipc rd imm => r (pc + imm) rd
    | .jal rd imm =>
      let t := pc + imm
      if jumpOK kd t then fin t (rset x rd nx) pages minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .jalr rd rs1 imm =>
      let t := (rget x rs1 + imm) &&& 0xFFFFFFFE
      if jumpOK kd t then fin t (rset x rd nx) pages minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .beq a b imm => if rget x a == rget x b then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .bne a b imm => if rget x a != rget x b then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .blt a b imm => if slt32 (rget x a) (rget x b) then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .bge a b imm => if slt32 (rget x a) (rget x b) then fin nx x pages minstret mcycle mtime mip cnt k else go (pc + imm)
    | .bltu a b imm => if rget x a < rget x b then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .bgeu a b imm => if rget x a < rget x b then fin nx x pages minstret mcycle mtime mip cnt k else go (pc + imm)
    | .lb rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then r (sext8 (rd8 pages ea)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lh rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then r (sext16 (rd16 pages ea)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lw rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then r (rd32 pages ea) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lbu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then r (rd8 pages ea).toUInt32 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lhu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then r (rd16 pages ea).toUInt32 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .sb a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then fin nx x (wr8 pages ea (rget x b).toUInt8) minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .sh a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then fin nx x (wr16 pages ea (rget x b)) minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .sw a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then fin nx x (wr32 pages ea (rget x b)) minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .addi rd a imm => r (rget x a + imm) rd
    | .slti rd a imm => r (if slt32 (rget x a) imm then 1 else 0) rd
    | .sltiu rd a imm => r (if rget x a < imm then 1 else 0) rd
    | .xori rd a imm => r (rget x a ^^^ imm) rd
    | .ori rd a imm => r (rget x a ||| imm) rd
    | .andi rd a imm => r (rget x a &&& imm) rd
    | .slli rd a sh => r (rget x a <<< sh) rd
    | .srli rd a sh => r (rget x a >>> sh) rd
    | .srai rd a sh => r (sra32 (rget x a) sh) rd
    | .add rd a b => r (rget x a + rget x b) rd
    | .sub rd a b => r (rget x a - rget x b) rd
    | .sll rd a b => r (rget x a <<< rget x b) rd
    | .slt rd a b => r (if slt32 (rget x a) (rget x b) then 1 else 0) rd
    | .sltu rd a b => r (if rget x a < rget x b then 1 else 0) rd
    | .xor rd a b => r (rget x a ^^^ rget x b) rd
    | .srl rd a b => r (rget x a >>> rget x b) rd
    | .sra rd a b => r (sra32 (rget x a) (rget x b)) rd
    | .or rd a b => r (rget x a ||| rget x b) rd
    | .and rd a b => r (rget x a &&& rget x b) rd
    | .mul rd a b => r (rget x a * rget x b) rd
    | .mulh rd a b => r (mulh32 (rget x a) (rget x b)) rd
    | .mulhsu rd a b => r (mulhsu32 (rget x a) (rget x b)) rd
    | .mulhu rd a b => r (mulhu32 (rget x a) (rget x b)) rd
    | .div rd a b => r (div32 (rget x a) (rget x b)) rd
    | .divu rd a b => r (divu32 (rget x a) (rget x b)) rd
    | .rem rd a b => r (rem32 (rget x a) (rget x b)) rd
    | .remu rd a b => r (remu32 (rget x a) (rget x b)) rd
    | .fence => fin nx x pages minstret mcycle mtime mip cnt k
    | .slow => slowF pc x pages minstret mcycle mtime mip minc cnt k
  else slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- One step on the state's fields. -/
@[inline] def stepF (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  stepFM k.misa pc x pages minstret mcycle mtime mip minc cnt k

/-! ## The step and the run, on the record -/

/-- One step: `none` when `RV32_Arch_Model` stops (never since M4's C slice: `RV32_Arch_Model.driverStep_isSome`). -/
def step (m : M) : Option M :=
  match stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k => some ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k => some ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .stop .. => none

/-- Why a run stopped: LIFT's stop reasons, shared by every engine (`LIFT/Engine.lean`). Here
`done` is HTIF reporting the end (Sail's `htif_done`), `unsupported` a step `RV32_Arch_Model` does not model
(a compressed instruction before M4's C slice; none since), `fuel` the step budget run out. -/
abbrev Stop := LIFT.Stop

/-- At most `n` steps, as the driver loop runs them: stop when HTIF is done, or at a step `RV32_Arch_Model`
does not model. Returns the state and the number of steps left. -/
def runN : Nat → M → M × Stop × Nat
  | 0, m => (m, .fuel, 0)
  | n + 1, m =>
    if m.k.htif.done then (m, .done, n + 1)
    else match step m with
      | some m' => runN n m'
      | none => (m, .unsupported, n + 1)

/-- `runN` with the state's fields as the loop's arguments: the simulator's loop. -/
def loop (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) : Nat → M × Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.htif.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loop pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => loop pc x pages minstret mcycle mtime mip minc cnt k n
      | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

/-- `loop` from a record. -/
@[noinline] def run (m : M) (n : Nat) : M × Stop × Nat :=
  loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path (`lift_run stats`). -/
def loopStats (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) (slow : Nat) : Nat → M × Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    if k.htif.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1, slow)
    else match stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => loopStats pc x pages minstret mcycle mtime mip minc cnt k (slow + 1) n
      | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1, slow)

/-- `loopStats` from a record. -/
@[noinline] def runStats (m : M) (n : Nat) : M × Stop × Nat × Nat :=
  loopStats m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRV32Sail.Fast_Engine
