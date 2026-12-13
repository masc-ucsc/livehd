/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `generated`: the step, made of `Fast_Engine`'s decoder and the generated functions (milestone G3)

The engine `generated` runs `Fast_Engine`'s state (`Fast_Engine.M`) with a step made of:
- `Fast_Engine`'s guards (`noIrq`: no interrupt can be taken; `ramOK pc 3`: the fetch reads RAM), its fetch
  (`rd32`) and its decoder (`fastDecode`), unchanged;
- for each decoded kind, the function `isem_gen` generated from the kind's `ISem` term (`Generated_Engine/Funs.lean`),
  on the decoder's fields, from `start m` (the next pc at pc + 4): the immediates as the decoder
  computes them (sign-extended, and LUI's and AUIPC's in place: the forms `rvForm`), the immediate shift
  amount and FENCE's fields from the word by a shift (the functions read their low bits);
- the functions are in continuation style; each arm passes `retK done doneR slow`: when the function
  retires, `Fast_Engine`'s end of a step (`fin`: Sail's `minstret` update and the clock) at the function's next
  pc, registers and pages, through one of two join points shared by the arms: `doneR` when a register
  write is pending (the function hands it over as the register and the value, and `doneR` does the
  step's one `rset`, as `fast`'s `r` does), else `done`; on anything else (a trap, including the term's
  own misaligned-jump and alignment traps, or a load or store that is not a plain RAM access) and on
  every word the decoder does not know, `Fast_Engine`'s slow path (`slowF`: `Arch_Model`'s own step on the view). So
  a branch ends in `done` with the next pc, as `fast`'s step does, no state record is built, and no arm
  writes a register itself (`genFin` is the same end in direct style, the form the proofs use).

Nothing here is hand-written instruction semantics: the semantics come from the terms through the
compiler. `genLoop` and `genLoopStats` are `Fast_Engine.loop` and `Fast_Engine.loopStats` with this step. The proof
that it is `Arch_Model`'s driver step on the view is `Generated_Engine/Sound.lean`.
-/
import LIFTRVSail.Generated_Engine.Funs

namespace LIFTRVSail.Generated_Engine

open LIFT LIFT.ISem LIFTRV LIFTRVSail.Fast_Engine

/-- The end of a step from a generated function's result: on `retire`, `Fast_Engine`'s end of a step at the
function's next pc, registers (with its pending write, `CS.regs`) and pages; on anything else, the slow
path. -/
@[inline] def genFin (r : Option (Outcome Arch_Model.ExceptionType 32 × CS)) (pc : UInt32) (x : Regs)
    (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  match r with
  | some (.retire, s') => fin s'.npc s'.regs s'.pages minstret mcycle mtime mip cnt k
  | _ => slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- The continuation an arm passes to a generated function (`genFin` in continuation style): on
`retire`, the end of a retired step at the function's next pc, registers and pages, `doneR` with the
pending register write's register and value when there is one, else `done`; on anything else, the slow
path. Inlined at each of the function's exits, where the state a branch leaves is a constructor and
whether a write is pending a literal: the branch jumps to `doneR` or `done` with the state's fields,
and the state is never built. -/
@[inline] def retK (done : UInt32 → Regs → Pages → R)
    (doneR : UInt32 → Regs → Pages → Reg → UInt32 → R) (slow : Unit → R) :
    Outcome Arch_Model.ExceptionType 32 → CS → R
  | .retire, s' => bif s'.w then doneR s'.npc s'.x s'.pages s'.rd s'.v else done s'.npc s'.x s'.pages
  | _, _ => slow ()

set_option hygiene false in
/-- An arm of `genStepFM` (and so of `genStepF`), on the context with `kd`: the generated function `f` from `start` (no write pending), in continuation
style (`retK`, and the slow path where an access declines), written out in each arm (not shared between
the arms through a local function holding the registers and pages, which would make every register
write and store copy them); the ends of a retired step (`done`, `doneR`) and the slow path (`slow`) are
shared. -/
local macro "arm " f:term : term =>
  `($f ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, kd⟩ ⟨pc + 4, x, pages, false, 0, 0⟩
    (retK done doneR slow) slow)

-- `done`, `doneR` and `slow` are used through the `arm` macro, which the unused-variables linter does
-- not see
set_option linter.unusedVariables false in
/-- One step of `generated` on the state's fields, with the decoder and the generated code reading `misa` from
`mi` (`kd`, the context's `K`) and everything else from `k` (see `Fast_Engine.stepFM`). `genStepF` is it at
`mi = k.misa`. -/
@[inline] def genStepFM (mi pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  let kd := k.withMisa mi
  if noIrq mip k && ramOK k pc 3 then
    let w := rd32 pages pc
    -- the end of a step that retired with no register write, shared by the arms
    let done (npc : UInt32) (x' : Regs) (pages' : Pages) : R :=
      fin npc x' pages' minstret mcycle mtime mip cnt k
    -- the end of a step that retired with a register write, shared by the arms: the step's one write
    -- (`fast`'s `r`)
    let doneR (npc : UInt32) (x' : Regs) (pages' : Pages) (rd : Reg) (v : UInt32) : R :=
      fin npc (rset x' rd v) pages' minstret mcycle mtime mip cnt k
    -- the slow path from the state before the step, shared by the arms
    let slow (_ : Unit) : R := slowF pc x pages minstret mcycle mtime mip minc cnt k
    match fastDecode w (kd.misa &&& 0x1000 != 0) with
    | .lui rd imm => arm (gen_LUI imm rd.val)
    | .auipc rd imm => arm (gen_AUIPC imm rd.val)
    | .jal rd imm => arm (gen_JAL imm rd.val)
    | .jalr rd rs1 imm => arm (gen_JALR imm rs1.val rd.val)
    | .beq a b imm => arm (gen_BEQ imm b.val a.val)
    | .bne a b imm => arm (gen_BNE imm b.val a.val)
    | .blt a b imm => arm (gen_BLT imm b.val a.val)
    | .bge a b imm => arm (gen_BGE imm b.val a.val)
    | .bltu a b imm => arm (gen_BLTU imm b.val a.val)
    | .bgeu a b imm => arm (gen_BGEU imm b.val a.val)
    | .lb rd a imm => arm (gen_LB imm a.val rd.val)
    | .lh rd a imm => arm (gen_LH imm a.val rd.val)
    | .lw rd a imm => arm (gen_LW imm a.val rd.val)
    | .lbu rd a imm => arm (gen_LBU imm a.val rd.val)
    | .lhu rd a imm => arm (gen_LHU imm a.val rd.val)
    | .sb a b imm => arm (gen_SB imm b.val a.val)
    | .sh a b imm => arm (gen_SH imm b.val a.val)
    | .sw a b imm => arm (gen_SW imm b.val a.val)
    | .addi rd a imm => arm (gen_ADDI imm a.val rd.val)
    | .slti rd a imm => arm (gen_SLTI imm a.val rd.val)
    | .sltiu rd a imm => arm (gen_SLTIU imm a.val rd.val)
    | .xori rd a imm => arm (gen_XORI imm a.val rd.val)
    | .ori rd a imm => arm (gen_ORI imm a.val rd.val)
    | .andi rd a imm => arm (gen_ANDI imm a.val rd.val)
    | .slli rd a _ => arm (gen_SLLI (w >>> 20) a.val rd.val)
    | .srli rd a _ => arm (gen_SRLI (w >>> 20) a.val rd.val)
    | .srai rd a _ => arm (gen_SRAI (w >>> 20) a.val rd.val)
    | .add rd a b => arm (gen_ADD b.val a.val rd.val)
    | .sub rd a b => arm (gen_SUB b.val a.val rd.val)
    | .sll rd a b => arm (gen_SLL b.val a.val rd.val)
    | .slt rd a b => arm (gen_SLT b.val a.val rd.val)
    | .sltu rd a b => arm (gen_SLTU b.val a.val rd.val)
    | .xor rd a b => arm (gen_XOR b.val a.val rd.val)
    | .srl rd a b => arm (gen_SRL b.val a.val rd.val)
    | .sra rd a b => arm (gen_SRA b.val a.val rd.val)
    | .or rd a b => arm (gen_OR b.val a.val rd.val)
    | .and rd a b => arm (gen_AND b.val a.val rd.val)
    | .mul rd a b => arm (gen_MUL b.val a.val rd.val)
    | .mulh rd a b => arm (gen_MULH b.val a.val rd.val)
    | .mulhsu rd a b => arm (gen_MULHSU b.val a.val rd.val)
    | .mulhu rd a b => arm (gen_MULHU b.val a.val rd.val)
    | .div rd a b => arm (gen_DIV b.val a.val rd.val)
    | .divu rd a b => arm (gen_DIVU b.val a.val rd.val)
    | .rem rd a b => arm (gen_REM b.val a.val rd.val)
    | .remu rd a b => arm (gen_REMU b.val a.val rd.val)
    | .fence => arm (gen_FENCE (w >>> 24) (w >>> 20))
    | .slow => slowF pc x pages minstret mcycle mtime mip minc cnt k
  else slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- One step of `generated` on the state's fields. -/
@[inline] def genStepF (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
  genStepFM k.misa pc x pages minstret mcycle mtime mip minc cnt k

/-- One step of `generated` on the record: `none` when `Arch_Model` stops (a compressed instruction it does not
model yet). -/
def genStep (m : M) : Option M :=
  match genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k => some ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k => some ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .stop .. => none

/-- `generated`'s run loop on the state's fields (`Fast_Engine.loop` with `genStepF`). -/
def genLoop (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.htif.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => genLoop pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => genLoop pc x pages minstret mcycle mtime mip minc cnt k n
      | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

/-- `genLoop` from a record. -/
@[noinline] def genRun (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  genLoop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path. -/
def genLoopStats (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) (slow : Nat) : Nat → M × Fast_Engine.Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    if k.htif.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1, slow)
    else match genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => genLoopStats pc x pages minstret mcycle mtime mip minc cnt k slow n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => genLoopStats pc x pages minstret mcycle mtime mip minc cnt k (slow + 1) n
      | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1, slow)

/-- `genLoopStats` from a record. -/
@[noinline] def genRunStats (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  genLoopStats m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRVSail.Generated_Engine
