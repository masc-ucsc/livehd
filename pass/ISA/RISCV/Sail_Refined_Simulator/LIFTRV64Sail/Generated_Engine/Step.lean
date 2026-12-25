/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `generated`: the step, made of `Fast_Engine`'s decoder and the generated functions

RV32's `Generated_Engine/Step.lean` at RV64. The engine `generated` runs `Fast_Engine`'s state (`Fast_Engine.M`) with
a step made of:
- `Fast_Engine`'s guards (`noIrq`: no interrupt can be taken; the pc 4-aligned and its translation for a fetch, Bare
  or a hit of the software TLB, a plain RAM address: `ramOK`), its fetch (`rd32` at the physical pc) and its decoder
  (`fastDecode`, with M when misa.M is on), unchanged;
- for each decoded kind, the function `isem_gen` generated from the kind's `ISem` term (`Generated_Engine/Funs.lean`),
  on the decoder's fields, from `start m` (the next pc at pc + 4): the immediates as the decoder computes them
  (sign-extended to 32 bits, and LUI's and AUIPC's in place: the forms `rvForm`), the shift amounts (6 bits, or 5
  for the word shifts) and FENCE's fields from the word (the functions read their low bits);
- the functions are in continuation style; each arm passes `retK done doneR slow`: when the function retires,
  `Fast_Engine`'s end of a step (`fin`: Sail's `minstret` update and the clock) at the function's next pc, registers
  and pages, through one of two join points shared by the arms: `doneR` when a register write is pending (the
  function hands it over as the register and the value, and `doneR` does the step's one `rset`, as `fast`'s `r`
  does), else `done`; on anything else (a trap, including the term's own misaligned-jump and alignment traps, a load
  or store whose translation is not a plain RAM access, a load whose TLB fill the target does not make) and on every
  word the decoder does not know, `Fast_Engine`'s slow path (`slowF`: `RV64_Arch_Model`'s own driver step on the view).
  So a branch ends in `done` with the next pc, as `fast`'s step does, no state record is built, and no arm writes a
  register itself (`genFin` is the same end in direct style, the form the proofs use).

Nothing here is hand-written instruction semantics: the semantics come from the terms through the compiler.
`genLoop` and `genLoopStats` are `Fast_Engine.loop` and `Fast_Engine.loopStats` with this step. Nothing is proved
here yet; the engine is tested against `RV64_Arch_Model` and Sail (`tests/rv64_riscv_tests.sh` with `ENGINE=generated`).
-/
import LIFTRV64Sail.Generated_Engine.Funs

namespace LIFTRV64Sail.Generated_Engine

open LIFT LIFT.ISem LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine

/-- The end of a step from a generated function's result: on `retire`, `Fast_Engine`'s end of a step at the
function's next pc, registers (with its pending write, `CS.regs`) and pages; on anything else, the slow path. -/
@[inline] def genFin (r : Option (Outcome RV64_Arch_Model.ExceptionType 64 × CS)) (pc : UInt64) (x : Regs)
    (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : R :=
  match r with
  | some (.retire, s') => fin s'.npc s'.regs s'.pages minstret mcycle mtime mip cnt k
  | _ => slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- The continuation an arm passes to a generated function (`genFin` in continuation style): on `retire`, the end
of a retired step at the function's next pc, registers and pages, `doneR` with the pending register write's
register and value when there is one, else `done`; on anything else, the slow path. Inlined at each of the
function's exits, where the state a branch leaves is a constructor and whether a write is pending a literal: the
branch jumps to `doneR` or `done` with the state's fields, and the state is never built. -/
@[inline] def retK (done : UInt64 → Regs → Pages → R)
    (doneR : UInt64 → Regs → Pages → Reg → UInt64 → R) (slow : Unit → R) :
    Outcome RV64_Arch_Model.ExceptionType 64 → CS → R
  | .retire, s' => bif s'.w then doneR s'.npc s'.x s'.pages s'.rd s'.v else done s'.npc s'.x s'.pages
  | _, _ => slow ()

set_option hygiene false in
/-- An arm of `genStepF`: the generated function `f` from `start` (no write pending), in continuation style
(`retK`, and the slow path where an access declines), written out in each arm (not shared between the arms through
a local function holding the registers and pages, which would make every register write and store copy them); the
ends of a retired step (`done`, `doneR`) and the slow path (`slow`) are shared. -/
local macro "arm " f:term : term =>
  `($f ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, kd⟩ ⟨pc + 4, x, pages, false, 0, 0⟩
    (retK done doneR slow) slow)

-- `done`, `doneR` and `slow` are used through the `arm` macro, which the unused-variables linter does not see
set_option linter.unusedVariables false in
/-- One step of `generated` on the state's fields, with the guards, the decoder and the generated functions reading
`K` (the translation flags, the software TLB, the HTIF window, `misa`) from `kd`, and the ends of a step and the slow
path from `k`. `genStepF` is it at `kd = k`; the loop folded to Bare translation and the profile's `misa`
(`Profile_Fold.lean`) calls it with `kd` a copy of `k` whose translation flags and misa bits are literals. -/
@[inline] def genStepFK (kd : K) (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) : R :=
  let h := kd.hot
  if noIrq mip h && pc &&& 3 == 0 then
    let ppc := xlF h pages pc
    if ramOK h ppc 3 then
      let w := rd32 pages ppc.toUInt32
      -- the end of a step that retired with no register write, shared by the arms
      let done (npc : UInt64) (x' : Regs) (pages' : Pages) : R :=
        fin npc x' pages' minstret mcycle mtime mip cnt k
      -- the end of a step that retired with a register write, shared by the arms: the step's one write
      -- (`fast`'s `r`)
      let doneR (npc : UInt64) (x' : Regs) (pages' : Pages) (rd : Reg) (v : UInt64) : R :=
        fin npc (rset x' rd v) pages' minstret mcycle mtime mip cnt k
      -- the slow path from the state before the step, shared by the arms
      let slow (_ : Unit) : R := slowF pc x pages minstret mcycle mtime mip minc cnt k
      match fastDecode w h.misaM with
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
      | .ld rd a imm => arm (gen_LD imm a.val rd.val)
      | .lbu rd a imm => arm (gen_LBU imm a.val rd.val)
      | .lhu rd a imm => arm (gen_LHU imm a.val rd.val)
      | .lwu rd a imm => arm (gen_LWU imm a.val rd.val)
      | .sb a b imm => arm (gen_SB imm b.val a.val)
      | .sh a b imm => arm (gen_SH imm b.val a.val)
      | .sw a b imm => arm (gen_SW imm b.val a.val)
      | .sd a b imm => arm (gen_SD imm b.val a.val)
      | .addi rd a imm => arm (gen_ADDI imm a.val rd.val)
      | .slti rd a imm => arm (gen_SLTI imm a.val rd.val)
      | .sltiu rd a imm => arm (gen_SLTIU imm a.val rd.val)
      | .xori rd a imm => arm (gen_XORI imm a.val rd.val)
      | .ori rd a imm => arm (gen_ORI imm a.val rd.val)
      | .andi rd a imm => arm (gen_ANDI imm a.val rd.val)
      | .slli rd a sh => arm (gen_SLLI sh a.val rd.val)
      | .srli rd a sh => arm (gen_SRLI sh a.val rd.val)
      | .srai rd a sh => arm (gen_SRAI sh a.val rd.val)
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
      | .addiw rd a imm => arm (gen_ADDIW imm a.val rd.val)
      | .slliw rd a sh => arm (gen_SLLIW sh a.val rd.val)
      | .srliw rd a sh => arm (gen_SRLIW sh a.val rd.val)
      | .sraiw rd a sh => arm (gen_SRAIW sh a.val rd.val)
      | .addw rd a b => arm (gen_ADDW b.val a.val rd.val)
      | .subw rd a b => arm (gen_SUBW b.val a.val rd.val)
      | .sllw rd a b => arm (gen_SLLW b.val a.val rd.val)
      | .srlw rd a b => arm (gen_SRLW b.val a.val rd.val)
      | .sraw rd a b => arm (gen_SRAW b.val a.val rd.val)
      | .mul rd a b => arm (gen_MUL b.val a.val rd.val)
      | .mulh rd a b => arm (gen_MULH b.val a.val rd.val)
      | .mulhsu rd a b => arm (gen_MULHSU b.val a.val rd.val)
      | .mulhu rd a b => arm (gen_MULHU b.val a.val rd.val)
      | .div rd a b => arm (gen_DIV b.val a.val rd.val)
      | .divu rd a b => arm (gen_DIVU b.val a.val rd.val)
      | .rem rd a b => arm (gen_REM b.val a.val rd.val)
      | .remu rd a b => arm (gen_REMU b.val a.val rd.val)
      | .mulw rd a b => arm (gen_MULW b.val a.val rd.val)
      | .divw rd a b => arm (gen_DIVW b.val a.val rd.val)
      | .divuw rd a b => arm (gen_DIVUW b.val a.val rd.val)
      | .remw rd a b => arm (gen_REMW b.val a.val rd.val)
      | .remuw rd a b => arm (gen_REMUW b.val a.val rd.val)
      | .fence => arm (gen_FENCE (w >>> 24) (w >>> 20))
      | .slow => slowF pc x pages minstret mcycle mtime mip minc cnt k
    else slowF pc x pages minstret mcycle mtime mip minc cnt k
  else slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- One step of `generated` on the state's fields. -/
@[inline] def genStepF (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) : R :=
  genStepFK k pc x pages minstret mcycle mtime mip minc cnt k

/-! ## The step and the run, on the record -/

/-- One step of `generated` on the record (total, as `RV64_Arch_Model.driverStep` is). -/
def genStep (m : M) : M :=
  match genStepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k => ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k => ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩

/-- `generated`'s run loop on the state's fields (`Fast_Engine.loop` with `genStepF`): at most `n` steps, stopping
when HTIF is done. Returns the state, why it stopped and the number of steps left. -/
def genLoop (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool)
    (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => genLoop pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => genLoop pc x pages minstret mcycle mtime mip minc cnt k n

/-- `genLoop` from a record. -/
@[noinline] def genRun (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  genLoop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- The same loop, counting the steps of the slow path. -/
def genLoopStats (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool)
    (k : K) (slow : Nat) : Nat → M × Fast_Engine.Stop × Nat × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0, slow)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1, slow)
    else match genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k =>
        genLoopStats pc x pages minstret mcycle mtime mip minc cnt k slow n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        genLoopStats pc x pages minstret mcycle mtime mip minc cnt k (slow + 1) n

/-- `genLoopStats` from a record. -/
@[noinline] def genRunStats (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  genLoopStats m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0 n

end LIFTRV64Sail.Generated_Engine
