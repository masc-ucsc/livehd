/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `generated`: the 63 RV64I and M instruction kinds as plain functions

RV32's `Generated_Engine/Funs.lean` at RV64. `isem_gen` (`pass/ISA/Shared/LIFT/ISemGen.lean`) specializes the
compiler on each kind's term (`LIFTRV64Sail/ISemTerms.lean`, read off Sail's RV64 `execute`) for `Fast_Engine`'s
state (`fastIface`, `Generated_Engine/Iface.lean`) and emits, for each kind `NAME`:
- `gen_NAME {ρ} (f0 … : UInt32) (m : Fast_Engine.M) (s : CS) (k : Outcome ExceptionType 64 → CS → ρ)
  (kf : Unit → ρ) : ρ`, `@[inline]`: straight-line code on machine words (`rget`, `rd*`, `wr*`, `UInt32` and
  `UInt64` operations) in continuation style, taking the kind's fields in the order of the table, each a `UInt32`
  in the form `rvForm` gives its sort (an immediate as the decoder computes it: sign-extended to 32 bits, or the
  upper immediate in place; any other field, its low bits), and ending each branch in `k o s'` (or `kf ()` where an
  access declines), a register write handed over in `s'` as its pending write (register and value), not done;
- `gen_NAME.eq : gen_NAME f0 … m s k kf = compileRunK fastIface ρ fm sem_NAME (REnv.cons f0 …) m s k kf`, with `fm`
  the term's fields' forms, by `rfl`, checked by the kernel.

Nothing below is written by hand except the list of kinds. The kinds are the 63 the compiler compiles on this
target: RV64I's base integer instructions (with LD, LWU, SD and the word forms ADDIW, SLLIW, SRLIW, SRAIW, ADDW,
SUBW, SLLW, SRLW, SRAW), FENCE, M and its word forms (MULW, DIVW, DIVUW, REMW, REMUW). The loads compile only
because the target makes the TLB fill their terms start with (`wrcsr xlatRCsr`: `FIface.wrCsr`, `wrCsrF`); the
control below shows the fill's test in `gen_LD`. The compiled engine runs the loads without that test (the last
section: `@[csimp]`, the read's own test decides the same). The AMOs, LR/SC (the reservation's CSR numbers, the fill for an
AMO's read and write), the CSR instructions (a CSR at a computed number) and the system instructions (the trap
return, the privilege, the TLB flush) are not compiled: `generated` runs them on `Fast_Engine`'s slow path, as
`fast` does.

All 63 functions compute their values on `UInt32` and `UInt64`: the compiler has machine forms for every operator at
64 bits (`W64.sx`, `W64.slt`, the 64-bit shifts and high products, `LIFT/ISemCompile.lean`). What is left of `BitVec` is a
trap's value (an `Outcome` field, which the step never reads: a trap goes to the slow path) and the target's `misa`
read in a jump's misaligned-target test (taken only when the target is not 4-aligned). `gen_ADDI` is, for example
(`#print LIFTRV64Sail.Generated_Engine.gen_ADDI`): `k .retire { npc := s.npc, x := s.regs, pages := s.pages,
w := true, rd := regIdx f2, v := rget s.regs (regIdx f1) + W64.sx f0 }`.
-/
import LIFT.ISemGen
import LIFTRV64Sail.Generated_Engine.Iface
import LIFTRV64Sail.ISemTerms

namespace LIFTRV64Sail.Generated_Engine

open LIFT.ISem LIFTRV64Sail.ISem

isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for
  sem_LUI sem_AUIPC sem_JAL sem_JALR sem_BEQ sem_BNE sem_BLT sem_BGE sem_BLTU sem_BGEU
  sem_LB sem_LH sem_LW sem_LD sem_LBU sem_LHU sem_LWU sem_SB sem_SH sem_SW sem_SD
  sem_ADDI sem_SLTI sem_SLTIU sem_XORI sem_ORI sem_ANDI sem_SLLI sem_SRLI sem_SRAI
  sem_ADD sem_SUB sem_SLL sem_SLT sem_SLTU sem_XOR sem_SRL sem_SRA sem_OR sem_AND
  sem_ADDIW sem_SLLIW sem_SRLIW sem_SRAIW sem_ADDW sem_SUBW sem_SLLW sem_SRLW sem_SRAW sem_FENCE
  sem_MUL sem_MULH sem_MULHSU sem_MULHU sem_DIV sem_DIVU sem_REM sem_REMU
  sem_MULW sem_DIVW sem_DIVUW sem_REMW sem_REMUW

/-! ## Controls

A term the compiler does not compile is refused, not emitted: CSRRW reads and writes a CSR at a computed number;
LR.D writes the reservation (`resValidCsr`, `resAddrCsr`), CSR numbers the target does not make. -/

/-- error: isem_gen: LIFTRV64Sail.ISem.sem_CSRRW is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for sem_CSRRW

/-- error: isem_gen: LIFTRV64Sail.ISem.sem_LR_D is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for sem_LR_D

/-! A load compiles only because the target makes the TLB fill its term starts with: `gen_LD` calls the fill
(`wrCsrF`, the test that the read's translation is Bare or a hit into RAM) before its read, a store (`gen_SD`, whose
term has no fill) does not, and on the same target without the fill (`wrCsr` none, the default) LD is refused. -/

/-- info: (true, false) -/
#guard_msgs in
#eval show Lean.MetaM (Bool × Bool) from do
  let uses (n : Lean.Name) : Lean.MetaM Bool :=
    return (← Lean.getConstInfo n).value!.getUsedConstants.contains ``wrCsrF
  return (← uses ``gen_LD, ← uses ``gen_SD)

namespace NoFill

/-- The target without the TLB fill. -/
@[inline] def fastIfaceNoFill : LIFT.ISem.FIface isemSig64 RV64_Arch_Model.ExceptionType Fast_Engine.M CS :=
  { fastIface with wrCsr := fun _ => none }

/-- error: isem_gen: LIFTRV64Sail.ISem.sem_LD is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIfaceNoFill forms rvForm unfolding fastIface rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for sem_LD

end NoFill

/-! ## The loads without the fill's test, by `@[csimp]`

A load's term makes the TLB fill (`wrCsrF`) before its read, and the fill's test (Bare, or a hit of the software TLB
for a read) decides nothing the read's own test does not: the read declines unless its translation is a plain RAM
address, which needs Bare or the same hit. So each load's code is its code on a target whose fill always succeeds
(`NoFillTest.fastIfaceNF`), whatever the state (`gen_LB_nf` … `gen_LWU_nf`, `@[csimp]`), and the compiled engine runs
that code: one translation per access, and no branch before the read, so the compiled code keeps its state in machine
registers (the fill's test, a branch, made the compiler join its two sides with the state as a heap record at every
load when translation is on). The engines' proofs read the code with the fill (`gen_LB` …). -/

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine

namespace NoFillTest

/-- The target whose TLB fill always succeeds (no test). -/
@[inline] def fastIfaceNF : LIFT.ISem.FIface isemSig64 RV64_Arch_Model.ExceptionType Fast_Engine.M CS :=
  { fastIface with wrCsr := fun c => if c = xlatRCsr then some fun _ s _ => some s else none }

isem_gen fastIfaceNF forms rvForm unfolding fastIface rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for
  sem_LB sem_LH sem_LW sem_LD sem_LBU sem_LHU sem_LWU

end NoFillTest

/-- No plain RAM access at the physical address 0. -/
theorem ramOK_zero (h : Hot) (mask : UInt64) : ramOK h 0 mask = false := by
  unfold ramOK
  have : ((0 : UInt64) ≥ 0x80000000) = False := by decide
  simp [this]

/-- When the fill's test fails, so does a read's translation (0, not a RAM address). -/
theorem xlR_of_fill (h : Hot) (pages : Pages) (a : UInt64)
    (hc : (h.bareD || look h.tags h.pas h.sp pages 2 a != 0) = false) : xlR h pages a = 0 := by
  unfold xlR
  simp only [Bool.or_eq_false_iff, bne_eq_false_iff_eq] at hc
  rw [hc.1]; exact hc.2

open Lean Elab Tactic Meta in
/-- Split the first `if-then-else` of the goal, deciding every `if` on that condition on both sides. -/
local elab "split_if" : tactic => liftMetaTactic fun g => do
  match ← splitIfTarget? g (useNewSemantics := true) with
  | some (s1, s2) => return [s1.mvarId, s2.mvarId]
  | none => throwError "split_if: no if-then-else to split"

/-- The misaligned test, then the fill's test, decided on both sides: true, the codes are the same; false, the read
declines on both (its translation is 0). -/
local macro "nofill_eq " f:ident g:ident : tactic => `(tactic| (
  funext ρ f0 f1 f2 m s k kf
  unfold $f $g wrCsrF
  split_if
  · rfl
  · split_if
    · rfl
    · rename_i hc
      simp only [Bool.not_eq_true] at hc
      rw [xlR_of_fill _ _ _ hc, ramOK_zero]
      rfl))

/-- LB's code is its code without the fill's test: the compiled engine runs `NoFillTest.gen_LB`. -/
@[csimp] theorem gen_LB_nf : @gen_LB = @NoFillTest.gen_LB := by nofill_eq gen_LB NoFillTest.gen_LB
@[csimp] theorem gen_LH_nf : @gen_LH = @NoFillTest.gen_LH := by nofill_eq gen_LH NoFillTest.gen_LH
@[csimp] theorem gen_LW_nf : @gen_LW = @NoFillTest.gen_LW := by nofill_eq gen_LW NoFillTest.gen_LW
@[csimp] theorem gen_LD_nf : @gen_LD = @NoFillTest.gen_LD := by nofill_eq gen_LD NoFillTest.gen_LD
@[csimp] theorem gen_LBU_nf : @gen_LBU = @NoFillTest.gen_LBU := by nofill_eq gen_LBU NoFillTest.gen_LBU
@[csimp] theorem gen_LHU_nf : @gen_LHU = @NoFillTest.gen_LHU := by nofill_eq gen_LHU NoFillTest.gen_LHU
@[csimp] theorem gen_LWU_nf : @gen_LWU = @NoFillTest.gen_LWU := by nofill_eq gen_LWU NoFillTest.gen_LWU

end LIFTRV64Sail.Generated_Engine
