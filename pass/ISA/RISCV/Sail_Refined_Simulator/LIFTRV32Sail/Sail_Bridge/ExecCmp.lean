/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the compressed instructions' `execute` (milestone M4: C)

Sail's RV32 `execute_C_*` (`InstsEnd.lean`) are calls of base `execute_*` on transformed fields;
`C_NOP` and `C_ILLEGAL` are constants. So Sail's `execute` on a compressed instruction is Sail's
`execute` on its base instruction `RV32_Arch_Model.expandC c`, as functions on states (`sail_execute_expandC`,
by unfolding: the same call with the same arguments), as `RV32_Arch_Model`'s is (`RV32_Arch_Model.execute_expandC`). Then:
- G2 (`sail_execute_C_isem`): Sail's `execute` on a compressed instruction is the base row's `ISem`
  term run on Sail's state, under `Rel` and the base instruction's side condition (G2's
  `sail_semOf_sound`);
- `ExecRel` for a compressed instruction is `ExecRel` for its base instruction (`exec_expandC`);
- **the execute lemma for every compressed instruction** (`exec_C`): the base instruction is ClassS
  (ClassI for all but C.EBREAK, C.NOP and `C_ILLEGAL`, whose base instructions EBREAK, FENCE.I and
  ILLEGAL are system kinds), so `exec_classS` gives it, with the base instruction's side condition
  (`ExecSideT`: a load or store in RAM, at a device register, misaligned or faulting).
-/
import LIFTRV32Sail.Sail_Bridge.ClassS
import LIFTRV32Sail.ISemTerms_Compressed

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem
open LIFTRV32Sail.ISem (archIface toResult archRun semOf execute_eq_isem)

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- **Sail's `execute` on a compressed instruction is its `execute` on the base instruction**
(every instruction; the identity on the others), as functions on states. -/
theorem sail_execute_expandC (c : RV32_Arch_Model.Instr) :
    LeanRV32IMC.Functions.execute (Instr.toSail c) = LeanRV32IMC.Functions.execute (Instr.toSail (RV32_Arch_Model.expandC c)) := by
  cases c <;> rfl

/-- **G2 for the compressed instructions.** Under `Rel` and the base instruction's side condition,
Sail's `execute` on a compressed instruction is the `ISem` term of its base instruction run on Sail's
state. -/
theorem sail_execute_C_isem {c : RV32_Arch_Model.Instr} {x : Inst LIFTRV.isemSig RV32_Arch_Model.ExceptionType}
    (hx : semOf (RV32_Arch_Model.expandC c) = some x) (h : Rel a s) (hs : ExecSide a (RV32_Arch_Model.expandC c)) :
    LeanRV32IMC.Functions.execute (Instr.toSail c) s = sailRun x.t x.env s := by
  rw [sail_execute_expandC]
  exact sail_semOf_sound hx h hs

/-- `ExecRel` for an instruction is `ExecRel` for its base instruction. -/
theorem exec_expandC (c : RV32_Arch_Model.Instr) : ExecRel a s c ↔ ExecRel a s (RV32_Arch_Model.expandC c) := by
  unfold ExecRel
  rw [sail_execute_expandC c, RV32_Arch_Model.execute_expandC a c]

/-- The base instruction of a compressed one is ClassS. -/
theorem classS_expandC (c : RV32_Arch_Model.Instr) (hc : RV32_Arch_Model.isC c = true) : classS (RV32_Arch_Model.expandC c) = true := by
  cases c
  all_goals first | (cases hc; done) | rfl

/-- The base instruction of a compressed one is not LWU (the RV64 load). -/
theorem expandC_not_LWU (c : RV32_Arch_Model.Instr) (hc : RV32_Arch_Model.isC c = true) :
    ∀ imm rs1 rd, RV32_Arch_Model.expandC c ≠ .LOAD imm rs1 rd true 4 := by
  intro imm rs1 rd he
  cases c
  all_goals first | (cases hc; done) | (cases he; done) | (simp only [RV32_Arch_Model.expandC] at he; cases he)

/-- **The execute lemma for the compressed instructions.** Under `Rel` and the base instruction's
side condition, Sail's `execute` on a compressed instruction returns `RV32_Arch_Model`'s result and a state related
to `RV32_Arch_Model`'s new machine, frame kept. -/
theorem exec_C (h : Rel a s) (c : RV32_Arch_Model.Instr) (hc : RV32_Arch_Model.isC c = true) (hs : ExecSideT a (RV32_Arch_Model.expandC c)) :
    ExecRel a s c :=
  (exec_expandC c).mpr (exec_classS h _ (classS_expandC c hc) hs (expandC_not_LWU c hc))

end LIFTRV32Sail.Sail_Bridge
