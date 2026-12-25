/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `RV32_Arch_Model`: the instructions, generated from Sail (milestone G5a)

`RV32_Arch_Model.execute` runs an instruction's `ISem` term on `RV32_Arch_Model`'s machine:

    execute m i = archRun t env m      where semOf i = some ⟨_, t, env⟩ (or semOfC i, compressed)

- The terms and the dispatches `semOf` (RV32I, M, the CSR and system instructions) and `semOfC` (the
  compressed instructions) are `LIFTRV32Sail/ISemTerms.lean`, a generated module: the reading of
  `pass/ISA/Shared/LIFT/ISemRead.lean` reads Sail's own `execute_*` into `ISem`, and the bridge's build checks
  that every term of the module is that reading (`Sail_Bridge/ISemSailRead.lean`). No instruction body is
  written by hand.
- `archRun` (`ISemIface.lean`) runs a term through `archIface`: `RV32_Arch_Model`'s registers, memory map (RAM, ROM,
  the CLINT, HTIF, an access fault), CSRs, privilege, CSR access check and trap return. These, with fetch,
  decode, traps and interrupts (`Step.lean`, `Trap.lean`, `Decode.lean`, `Csr.lean`, `Mem.lean`), are the
  control layer, written by hand and mirroring Sail by name.
- An instruction no decoder makes and no term covers (a load or store of a width other than 1, 2 or 4 bytes,
  LWU, the `mul_op` forms the decoder never gives, `C_UNSUPPORTED`) runs the hand-written body
  (`execute_hand`), so that statements made over every instruction keep their meaning.

**The cross-check.** M2.1's hand-written bodies (`Exec_Hand.lean`, `execute_hand`) are kept: G1's reifier proof
shows each equal to the generated term (`execute_hand_eq_isem`, `execute_hand_eq_isemC`), so `execute` is
`execute_hand` on every instruction (`execute_eq_hand`). Proofs written against the hand-written bodies before
G5a use them through this equation.
-/
import LIFTRV32Sail.ISemTerms
import LIFTRV32Sail.ISemIface

namespace LIFTRV32Sail.RV32_Arch_Model

open LIFT.ISem LIFTRV32Sail.ISem

/-- **`RV32_Arch_Model`'s instructions** (milestone G5a): the instruction's `ISem` term, read off Sail's `execute_*`,
run on the machine (`archRun`); the hand-written body on an instruction no term covers. -/
def execute (m : Machine) (i : Instr) : ExecutionResult × Machine :=
  match semOf i with
  | some x => archRun x.t x.env m
  | none =>
    match semOfC i with
    | some x => archRun x.t x.env m
    | none => execute_hand m i

end LIFTRV32Sail.RV32_Arch_Model

namespace LIFTRV32Sail.ISem

open LIFT.ISem LIFTRV32Sail.RV32_Arch_Model

/-- No instruction has a row in both dispatches. -/
theorem semOfC_of_semOf {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x) : semOfC i = none := by
  unfold semOf at h
  split at h
  all_goals first | contradiction | rfl

/-- `RV32_Arch_Model.execute` on an instruction of the table is the instruction's `ISem` term run on `RV32_Arch_Model`'s
machine (by definition since G5a; G1's theorem, same statement). -/
theorem semOf.sound {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x) (m : Machine) :
    execute m i = archRun x.t x.env m := by
  simp only [execute, h]

/-- The same for a compressed instruction, with its own term (`semOfC`). -/
theorem semOfC.sound {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOfC i = some x) (m : Machine) :
    execute m i = archRun x.t x.env m := by
  have h0 : semOf i = none := by
    cases h1 : semOf i with
    | none => rfl
    | some y => rw [semOfC_of_semOf h1] at h; cases h
  simp only [execute, h0, h]

/- Each row's equation, as G1's reifier stated it (`sem_<NAME>.eq : ∀ fields m, execute m instr = archRun
sem_<NAME> env m`; by definition since G5a), and the same for the compressed rows (`sem_C_<NAME>.eq`). -/
isem_row_eqs semOf semOf.sound
isem_row_eqs semOfC semOfC.sound

/-- `RV32_Arch_Model.execute` on any of the 62 instruction kinds is the instruction's `ISem` term run on `RV32_Arch_Model`'s
machine: the outcome as Sail's `ExecutionResult`, and the same machine. -/
theorem execute_eq_isem {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x)
    (m : Machine) : execute m i = archRun x.t x.env m :=
  semOf.sound h m

/-- The table: the 62 rows of the generated dispatch (`semRows`), each with its proof. -/
def archTable : Array (Entry execute archRun) :=
  semRows.map fun r => ⟨r.name, r.Γ, r.t, r.instr, fun env m => semOf.sound (r.disp env) m⟩

/-- The same, row by row: every row of `archTable`, on any fields and any machine. -/
theorem archTable_sound : ∀ e ∈ archTable, ∀ (env : Env e.Γ) (m : Machine),
    execute m (e.instr env) = archRun e.t env m :=
  fun e _ => e.sound

/-! ## The cross-check: the hand-written bodies are the generated terms -/

/-- G1's configuration with `RV32_Arch_Model`'s compressed instructions and register helpers (the cross-check of the
compressed rows). -/
def archReifyC : LIFT.ISemReify.Config :=
  { archReify with
    simp := archReify.simp ++ #[``execute_C_NOP, ``execute_C_ADDI4SPN, ``execute_C_LW, ``execute_C_SW,
      ``execute_C_ADDI, ``execute_C_JAL, ``execute_C_LI, ``execute_C_ADDI16SP, ``execute_C_LUI, ``execute_C_SRLI,
      ``execute_C_SRAI, ``execute_C_ANDI, ``execute_C_SUB, ``execute_C_XOR, ``execute_C_OR, ``execute_C_AND,
      ``execute_C_J, ``execute_C_BEQZ, ``execute_C_BNEZ, ``execute_C_SLLI, ``execute_C_LWSP, ``execute_C_SWSP,
      ``execute_C_JR, ``execute_C_JALR, ``execute_C_MV, ``execute_C_EBREAK, ``execute_C_ADD, ``creg2reg_idx,
      ``zreg, ``ra, ``sp] }

/-- **The hand-written bodies are Sail's terms** (the cross-check, G1's reifier proof per row): on every
instruction of the table, `execute_hand` (M2.1) is the generated term run on `RV32_Arch_Model`'s machine. -/
theorem execute_hand_eq_isem {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf i = some x)
    (m : Machine) : execute_hand m i = archRun x.t x.env m := by
  unfold semOf at h
  split at h
  all_goals first
    | contradiction
    | (cases h; isem_prove_terms archReify)

/-- The same for the compressed rows. -/
theorem execute_hand_eq_isemC {i : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOfC i = some x)
    (m : Machine) : execute_hand m i = archRun x.t x.env m := by
  unfold semOfC at h
  split at h
  all_goals first
    | contradiction
    | (cases h; isem_prove_terms archReifyC)

end LIFTRV32Sail.ISem

namespace LIFTRV32Sail.RV32_Arch_Model

open LIFT.ISem LIFTRV32Sail.ISem

/-- **`execute` is the hand-written `execute_hand`**, on every instruction and every machine (the
cross-check; by definition where no term covers the instruction). -/
theorem execute_eq_hand (m : Machine) (i : Instr) : execute m i = execute_hand m i := by
  unfold execute
  split
  · rename_i x h; exact (execute_hand_eq_isem h m).symm
  · split
    · rename_i x h; exact (execute_hand_eq_isemC h m).symm
    · rfl

/-- A compressed instruction executes as its base instruction (every instruction, every machine). -/
theorem execute_expandC (m : Machine) (i : Instr) : execute m i = execute m (expandC i) := by
  rw [execute_eq_hand, execute_eq_hand, execute_hand_expandC]

end LIFTRV32Sail.RV32_Arch_Model
