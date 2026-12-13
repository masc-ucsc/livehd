/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1), `Arch_Model`: the instructions, generated from Sail

`Arch_Model.execute` runs an instruction's `ISem` term on the RV64 `Arch_Model`'s machine:

    execute m i = archRun t env m      where semOf i = some ⟨_, t, env⟩ (or semOfC i, compressed)

- The terms and the dispatches `semOf` and `semOfC` are `LIFTRV64Sail/ISemTerms.lean`, a generated module: the
  reading of `pass/ISA/Shared/LIFT/ISemRead.lean` reads Sail's own RV64 `execute_*` into `ISem`, and the bridge's build
  checks that every term of the module is that reading (`Sail_Bridge/Read.lean`). No instruction body is written by
  hand; there are no hand-written bodies at all on RV64 (route 1's RV32 `Arch_Model` keeps M2.1's as a cross-check).
- `archRun` (`ISemIface.lean`) runs a term through `archIface`; it, fetch, decode, traps, interrupts and the CSR
  file are the control layer, written by hand.
- One hand-written fix-up, in the control layer: **an AMO whose access faults.** Sail's AMO reads with the access
  type `ReadWrite`, whose fault is the store/AMO access fault (`E_SAMO_Access_Fault`); `ISem`'s `load` has no access
  type, and `archIface`'s read gives the load access fault. An AMO's term traps from its `load` only by that fault
  (the misalignment is tested before, with its own cause), so `execute` turns it into Sail's cause. The bridge's
  theorems cover AMOs in RAM only (`Sail_Bridge/ReadCfg.lean`, `ReadSide`), where no fault arises.
- An instruction no term covers (none of the decoder's: a load or store of another width, `AMOCAS`, an AMO or LR/SC of
  another width) is an illegal instruction.
-/
import LIFTRV64Sail.ISemTerms

namespace LIFTRV64Sail.Arch_Model

open LIFT.ISem LIFTRV64Sail.ISem

/-- Is the instruction an AMO (its term's access faults as a store). -/
def Instr.isAMO : Instr → Bool
  | .AMO .. => true
  | _ => false

/-- The AMO fix-up: a load access fault of an AMO's term is Sail's store/AMO access fault. -/
def amoFault (i : Instr) : ExecutionResult → ExecutionResult
  | .Memory_Exception v .E_Load_Access_Fault => if i.isAMO then .Memory_Exception v .E_SAMO_Access_Fault
      else .Memory_Exception v .E_Load_Access_Fault
  | r => r

/-- **The RV64 `Arch_Model`'s instructions**: the instruction's `ISem` term, read off Sail's `execute_*`, run on the
machine (`archRun`); an instruction no term covers is illegal. -/
def execute (m : Machine) (i : Instr) : ExecutionResult × Machine :=
  match semOf i with
  | some x => let r := archRun x.t x.env m; (amoFault i r.1, r.2)
  | none =>
    match semOfC i with
    | some x => archRun x.t x.env m
    | none => (.Illegal_Instruction, m)

end LIFTRV64Sail.Arch_Model

namespace LIFTRV64Sail.ISem

open LIFT.ISem LIFTRV64Sail.Arch_Model

/-- On an instruction of the table that is not an AMO, `execute` is the term run on the machine. -/
theorem semOf.sound {i : Instr} {x : Inst isemSig64 ExceptionType} (h : semOf i = some x) (hA : i.isAMO = false)
    (m : Machine) : execute m i = archRun x.t x.env m := by
  simp only [execute, h]
  cases r : archRun x.t x.env m with
  | mk o m' =>
    simp only
    cases o <;> try rfl
    rename_i v e
    cases e <;> simp [amoFault, hA]

end LIFTRV64Sail.ISem
