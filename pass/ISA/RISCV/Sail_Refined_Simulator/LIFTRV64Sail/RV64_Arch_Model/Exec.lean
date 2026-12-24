/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: the instructions, generated from Sail

`RV64_Arch_Model.execute` runs an instruction's `ISem` term on the RV64 `RV64_Arch_Model`'s machine:

    execute m i = archRun t env m      where semOf i = some ⟨_, t, env⟩ (or semOfC i, compressed)

- The terms and the dispatches `semOf` and `semOfC` are `LIFTRV64Sail/ISemTerms.lean`, a generated module: the
  reading of `pass/ISA/Shared/LIFT/ISemRead.lean` reads Sail's own RV64 `execute_*` into `ISem`, and the bridge's build
  checks that every term of the module is that reading (`Sail_Bridge/Read.lean`). No instruction body is written by
  hand; there are no hand-written bodies at all on RV64 (route 1's RV32 `RV32_Arch_Model` keeps M2.1's as a cross-check).
- `archRun` (`ISemIface.lean`) runs a term through `archIface`; it, fetch, decode, traps, interrupts and the CSR
  file are the control layer, written by hand.
- Two hand-written fix-ups, in the control layer, both for **an AMO whose access faults**. Sail's AMO translates its
  address once for a read and write (`ReadWrite`) and faults with the store/AMO cause; `ISem`'s `load` has no access
  type: `archIface`'s read translates for a read and faults with the load cause. So (1) an aligned AMO whose
  `ReadWrite` translation fails traps with Sail's fault before its term runs (`amoPre`), and (2) a load fault of an
  AMO's term (its physical read faults after the translation, or its read translation faults) is Sail's store/AMO
  fault of the same kind (`amoFault`). The bridge's theorems cover AMOs whose translation succeeds into RAM
  (`Sail_Bridge/ReadCfg.lean`, `ReadSide`), where neither arises.
- An instruction no term covers (none of the decoder's: a load or store of another width, `AMOCAS`, an AMO or LR/SC of
  another width) is an illegal instruction.
-/
import LIFTRV64Sail.ISemTerms

namespace LIFTRV64Sail.RV64_Arch_Model

open LIFT.ISem LIFTRV64Sail.ISem

/-- Is the instruction an AMO (its term's access faults as a store). -/
def Instr.isAMO : Instr → Bool
  | .AMO .. => true
  | _ => false

/-- The AMO fix-up of a fault: a load fault of an AMO's term is Sail's store/AMO fault of the same kind. -/
def amoFault (i : Instr) : ExecutionResult → ExecutionResult
  | .Memory_Exception v .E_Load_Access_Fault => if i.isAMO then .Memory_Exception v .E_SAMO_Access_Fault
      else .Memory_Exception v .E_Load_Access_Fault
  | .Memory_Exception v .E_Load_Page_Fault => if i.isAMO then .Memory_Exception v .E_SAMO_Page_Fault
      else .Memory_Exception v .E_Load_Page_Fault
  | r => r

/-- The AMO fix-up before the term: an aligned AMO whose `ReadWrite` translation fails traps with that fault (Sail's
`execute_AMO`: the alignment check, then `translateAddr`); `none`: run the term. -/
def amoPre (m : Machine) : Instr → Option ExecutionResult
  | .AMO _ _ _ _ rs1 w _ =>
    let va := rX_bits m rs1
    if va.toNat % w == 0 then
      match xlatPA m va .ReadWrite with
      | .Err e => some (.Memory_Exception va e)
      | .Ok _ => none
    else none
  | _ => none

/-- **The RV64 `RV64_Arch_Model`'s instructions**: the instruction's `ISem` term, read off Sail's `execute_*`, run on the
machine (`archRun`), with the AMO fix-ups; an instruction no term covers is illegal. -/
def execute (m : Machine) (i : Instr) : ExecutionResult × Machine :=
  match semOf i with
  | some x =>
    if i.isAMO then
      match amoPre m i with
      | some r => (r, m)
      | none => let r := archRun x.t x.env m; (amoFault i r.1, r.2)
    else archRun x.t x.env m
  | none =>
    match semOfC i with
    | some x => archRun x.t x.env m
    | none => (.Illegal_Instruction, m)

end LIFTRV64Sail.RV64_Arch_Model

namespace LIFTRV64Sail.ISem

open LIFT.ISem LIFTRV64Sail.RV64_Arch_Model

/-- On an instruction of the table that is not an AMO, `execute` is the term run on the machine. -/
theorem semOf.sound {i : Instr} {x : Inst isemSig64 ExceptionType} (h : semOf i = some x) (hA : i.isAMO = false)
    (m : Machine) : execute m i = archRun x.t x.env m := by
  simp only [execute, h, hA, Bool.false_eq_true, ite_false]

end LIFTRV64Sail.ISem
