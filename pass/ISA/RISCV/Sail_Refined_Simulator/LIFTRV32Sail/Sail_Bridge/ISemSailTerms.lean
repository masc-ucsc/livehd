/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge through `ISem` (milestone G2): `RV32_Arch_Model` = Sail on every `ISem` kind

G1 read `RV32_Arch_Model`'s 46 instruction kinds of RV32I and M into `ISem` terms (`LIFTRV32Sail/ISemTerms.lean`:
`archTable`, `semOf`, `execute_eq_isem`). G2 has three parts: the simulation, once for every term
(`ISemSail.lean`), and the two below, for the same terms:

2. **Per instruction, generated** (`sail_semOf_sound`): Sail's own `execute` on the instruction is
   the term run on Sail's state through `sailIface` (`sailRun`, `ISemSail.lean`), under `Rel` and
   the instruction's side condition (`ExecSide`, M2.4's). Its cases come from `semOf`'s
   definition (`split`); the 46 of RV32I and M are each proved by the bridge tactic `isem_bridge
   sailBridge` (`pass/ISA/Shared/LIFT/ISemBridge.lean`, `ISemSailReify.lean`), nothing per instruction
   written by hand, and the 16 CSR and system ones (milestone M4) by `ISemSailSys.lean`'s theorems
   (`sys_sound`); the kernel checks every case.
3. **The composition** (`exec_isem`): `RV32_Arch_Model.execute = archRun term` (G1), `archRun term ~ sailRun
   term` under `Rel` (the simulation theorem, part 1: `sail_sim_run`), and
   `sailRun term = Sail's execute` (part 2) give M2.4's `ExecRel` for every instruction `semOf` covers:
   Sail's `execute` returns `RV32_Arch_Model`'s result and a state related to `RV32_Arch_Model`'s new machine, with the
   frame unchanged.

What it adds to M2.4: the 8 kinds of M (MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU), with no side
condition (`exec_M`). `exec_classI` (M2.4) is unchanged; `exec_classI_isem` re-derives it on the
new route for every ClassI instruction but the RV64 shape `LOAD _ _ _ true 4` (LWU), which has no
`ISem` row.

The side conditions are M2.4's (`ExecSide`): a jump or branch target is even (Sail's `jump_to`
asserts it), a load or store is `MemOK` (a width of 1, 2 or 4 bytes, aligned, in RAM, not a
device); the CSR and system instructions have none. The simulation needs, for each term, that it
reads only `misa` and `mstatus` at a literal CSR number and writes none there (`semOf_csrs`, by
evaluation) and that its accesses are `MemOK` where `RV32_Arch_Model`'s run reaches them, its CSR accesses at a
computed number only where `RV32_Arch_Model`'s check passes (`semOf_accessOK`, from `ExecSide`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ISemSailSys

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem
open LIFTRV32Sail.ISem (archIface toResult archRun semOf execute_eq_isem)

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- **Sail's `execute` is each term run on Sail's state** (part 2 of G2, generated): for every
instruction of `semOf`'s table, under `Rel` and the instruction's side condition, Sail's `execute`
on its image is `sailRun` of its `ISem` term. One case per row of `semOf`, each closed by the bridge
tactic. -/
theorem sail_semOf_sound {i : RV32_Arch_Model.Instr} {x : Inst LIFTRV.isemSig RV32_Arch_Model.ExceptionType} (hx : semOf i = some x)
    (h : Rel a s) (hs : ExecSide a i) :
    LeanRV32IMC.Functions.execute (Instr.toSail i) s = sailRun x.t x.env s := by
  unfold semOf at hx
  split at hx
  all_goals first
    | contradiction
    | (cases hx; sys_sound)
    | (cases hx; isem_bridge sailBridge)

/-- Every term of the table reads only `misa` and `mstatus` at a literal CSR number and writes none at a
literal number (by evaluation); the CSR instructions' reads and writes are at a computed number. -/
theorem semOf_csrs {i : RV32_Arch_Model.Instr} {x : Inst LIFTRV.isemSig RV32_Arch_Model.ExceptionType} (hx : semOf i = some x) :
    x.t.csrsIn csrRd csrWr = true := by
  unfold semOf at hx
  split at hx
  all_goals first
    | contradiction
    | (cases hx; rfl)

/-- Every load and store a term of the table reaches on `RV32_Arch_Model`'s run is `MemOK`, given the
instruction's side condition. -/
theorem semOf_accessOK {i : RV32_Arch_Model.Instr} {x : Inst LIFTRV.isemSig RV32_Arch_Model.ExceptionType} (hx : semOf i = some x)
    (hs : ExecSide a i) : x.t.AccessOK archIface memOK a x.env a := by
  unfold semOf at hx
  split at hx
  all_goals first
    | contradiction
    | (cases hx; sys_accessOK)
    | (cases hx; simp only [ExecSide] at hs; isem_unfold; simp [Stmt.AccessOK, Expr.eval, archIface, memOK, hs])

/-- **`RV32_Arch_Model` equals Sail on every instruction of the `ISem` table** (milestone G2): for an
instruction `semOf` covers (the 38 base integer kinds and the 8 of M), under `Rel` and its side
condition, Sail's `execute` returns `RV32_Arch_Model`'s result and a state that holds `RV32_Arch_Model`'s new machine,
with the frame unchanged. Composed from G1 (`execute_eq_isem`), the simulation theorem
(`sail_sim_run`, once for every term) and the generated `sail_semOf_sound`. -/
theorem exec_isem (h : Rel a s) {i : RV32_Arch_Model.Instr} (hi : (semOf i).isSome = true) (hs : ExecSide a i) :
    ExecRel a s i := by
  obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
  obtain ⟨h1, h2, h3⟩ := sail_sim_run h x.t x.env (semOf_csrs hx) (semOf_accessOK hx hs)
  refine ⟨(x.t.run sailIface x.env s).2, ?_, ?_, h3⟩
  · rw [sail_semOf_sound hx h hs, h1, execute_eq_isem hx a]
  · rw [execute_eq_isem hx a]
    exact h2

/-! ## The M instructions, and ClassI again -/

/-- The 8 kinds of M, as the decoder makes them: MUL, MULH, MULHSU, MULHU (Sail's `mul_op` of each
encoding), DIV, DIVU, REM, REMU. -/
def mKind : RV32_Arch_Model.Instr → Bool
  | .MUL _ _ _ ⟨false, true, true⟩ | .MUL _ _ _ ⟨true, true, true⟩ | .MUL _ _ _ ⟨true, true, false⟩
  | .MUL _ _ _ ⟨true, false, false⟩ | .DIV _ _ _ _ | .REM _ _ _ _ => true
  | _ => false

theorem mKind_semOf {i : RV32_Arch_Model.Instr} (hi : mKind i = true) : (semOf i).isSome = true := by
  match i, hi with
  | .MUL _ _ _ ⟨false, true, true⟩, _ | .MUL _ _ _ ⟨true, true, true⟩, _ | .MUL _ _ _ ⟨true, true, false⟩, _
  | .MUL _ _ _ ⟨true, false, false⟩, _ => rfl
  | .DIV _ _ _ u, _ | .REM _ _ _ u, _ => cases u <;> rfl

/-- **`RV32_Arch_Model` equals Sail on the M instructions** (new with G2; M2.4 covers only ClassI): under
`Rel`, with no side condition. -/
theorem exec_M (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : mKind i = true) : ExecRel a s i := by
  refine exec_isem h (mKind_semOf hi) ?_
  match i, hi with
  | .MUL _ _ _ ⟨false, true, true⟩, _ | .MUL _ _ _ ⟨true, true, true⟩, _ | .MUL _ _ _ ⟨true, true, false⟩, _
  | .MUL _ _ _ ⟨true, false, false⟩, _ | .DIV _ _ _ _, _ | .REM _ _ _ _, _ => trivial

/-! ## The CSR and system instructions (milestone M4) -/

/-- The CSR and system instructions: CSRRW, CSRRS, CSRRC and their immediate forms, ECALL, EBREAK, MRET, SRET,
WFI, FENCE.I, FENCE.TSO, the reserved fences, and ILLEGAL (an encoding the decoder does not know). -/
def sysKind : RV32_Arch_Model.Instr → Bool
  | .CSRReg .. | .CSRImm .. | .ECALL | .EBREAK | .MRET | .SRET | .WFI | .FENCEI | .FENCE_TSO
  | .FENCEI_RESERVED .. | .FENCE_RESERVED .. | .ILLEGAL _ => true
  | _ => false

theorem sysKind_semOf {i : RV32_Arch_Model.Instr} (hi : sysKind i = true) : (semOf i).isSome = true := by
  cases i with
  | CSRReg _ _ _ op => cases op <;> rfl
  | CSRImm _ _ _ op => cases op <;> rfl
  | _ => first | rfl | simp [sysKind] at hi

/-- **`RV32_Arch_Model` equals Sail on the CSR and system instructions** (milestone M4, in M2.4's form `ExecRel`): under
`Rel`, with no side condition. Composed by `exec_isem` from G1, the simulation (the CSR reads and writes where
`RV32_Arch_Model`'s check passes, `Sail_Bridge/Csr.lean`) and the per-kind theorems (`ISemSailSys.lean`). The results: retire
(a CSR access that passes the check, MRET from Machine, the fences), `Illegal_Instruction` (a CSR access that fails
it, MRET from User, SRET, WFI from User, ILLEGAL), `Trap` (ECALL), `Memory_Exception` (EBREAK), `Enter_Wait` (WFI
from Machine). -/
theorem exec_sys (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : sysKind i = true) : ExecRel a s i :=
  exec_isem h (sysKind_semOf hi) (by cases i <;> simp_all [sysKind, ExecSide])

/-- Every ClassI instruction with its side condition is in the `ISem` table, but the RV64 load
`LOAD _ _ _ true 4` (LWU), which the decoder never makes. -/
theorem classI_semOf {i : RV32_Arch_Model.Instr} (hi : classI i = true) (hs : ExecSide a i)
    (hu : ∀ imm rs1 rd, i ≠ .LOAD imm rs1 rd true 4) : (semOf i).isSome = true := by
  cases i with
  | UTYPE _ _ op => cases op <;> rfl
  | JAL => rfl
  | JALR => rfl
  | BTYPE _ _ _ op => cases op <;> rfl
  | ITYPE _ _ _ op => cases op <;> rfl
  | SHIFTIOP _ _ _ op => cases op <;> rfl
  | RTYPE _ _ _ op => cases op <;> rfl
  | LOAD imm rs1 rd u w =>
    have hw := hs.width
    rcases hw with rfl | rfl | rfl <;> cases u <;> first | rfl | exact absurd rfl (hu imm rs1 rd)
  | STORE _ _ _ w =>
    have hw := hs.width
    rcases hw with rfl | rfl | rfl <;> rfl
  | FENCE => rfl
  | _ => simp [classI] at hi

/-- M2.4's `exec_classI`, on the new route: every ClassI instruction but LWU (`classI_semOf`). -/
theorem exec_classI_isem (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classI i = true) (hs : ExecSide a i)
    (hu : ∀ imm rs1 rd, i ≠ .LOAD imm rs1 rd true 4) : ExecRel a s i :=
  exec_isem h (classI_semOf hi hs hu) hs

/-! ## The control: the bridge refuses a wrong term

The proof of `sail_semOf_sound` is made by a program that is not trusted; the kernel checks it. The
control shows that the program does not prove everything: on Sail's ADD against SUB's term, and on
Sail's LW against LH's term, a case stays open and `isem_bridge` fails. -/

#isem_bridge_refuses sailBridge ∀ (a : RV32_Arch_Model.Machine) (s : St) (rs2 rs1 rd : BitVec 5), Rel a s →
  ExecSide a (.RTYPE rs2 rs1 rd .ADD) →
  LeanRV32IMC.Functions.execute (Instr.toSail (.RTYPE rs2 rs1 rd .ADD)) s =
    sailRun LIFTRV32Sail.ISem.sem_SUB (.cons rs2 (.cons rs1 (.cons rd .nil))) s

#isem_bridge_refuses sailBridge ∀ (a : RV32_Arch_Model.Machine) (s : St) (imm : BitVec 12) (rs1 rd : BitVec 5), Rel a s →
  ExecSide a (.LOAD imm rs1 rd false 4) →
  LeanRV32IMC.Functions.execute (Instr.toSail (.LOAD imm rs1 rd false 4)) s =
    sailRun LIFTRV32Sail.ISem.sem_LH (.cons imm (.cons rs1 (.cons rd .nil))) s

end LIFTRV32Sail.Sail_Bridge
