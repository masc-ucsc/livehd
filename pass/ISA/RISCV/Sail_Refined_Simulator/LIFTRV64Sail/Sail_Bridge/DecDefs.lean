/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the kinds, and what the step needs of the decoders

- `covered i`: the instruction is in one of the dispatch tables (`semOf`, 102 base kinds; `semOfC`, 34 compressed),
  the kinds the per-instruction theorem covers (`Exec.lean`);
- `offsetEven i`: a JAL's or branch's offset is even;
- `DecCov`: every instruction `RV64_Arch_Model`'s decoders return is covered, with an even offset (proved in
  `DecodeCov.lean`, used by the step in `StepRun.lean`).

Kept apart so that the decoders' proof does not depend on the bridge's other modules.
-/
import LIFTRV64Sail.ISemTerms
import LIFTRV64Sail.RV64_Arch_Model.Decode

namespace LIFTRV64Sail.Sail_Bridge

open LIFTRV64Sail.ISem (semOf semOfC)

/-- The kinds: an instruction of `semOf`'s tables (102 base kinds) or of `semOfC`'s (34 compressed). -/
def covered (i : RV64_Arch_Model.Instr) : Prop := (semOf i).isSome = true ∨ (semOfC i).isSome = true

/-- A decoded JAL's or branch's offset is even. -/
def offsetEven : RV64_Arch_Model.Instr → Prop
  | .JAL imm _ => imm.getLsbD 0 = false
  | .BTYPE imm _ _ _ => imm.getLsbD 0 = false
  | _ => True

theorem append_zero_lsb {n : Nat} (x : BitVec n) : (x ++ 0#1).getLsbD 0 = false := by
  simp [BitVec.getElem_append]

/-- What the step needs of the decoders: every instruction they return is a kind with an even jump
offset (`DecodeCov.lean` proves it for every word and parcel, `decCov`). -/
structure DecCov : Prop where
  base : ∀ (m : RV64_Arch_Model.Machine) (w : BitVec 32), w.extractLsb 1 0 = 0b11#2 →
    covered (RV64_Arch_Model.ext_decode m w) ∧ offsetEven (RV64_Arch_Model.ext_decode m w)
  cmp : ∀ (h : BitVec 16), covered (RV64_Arch_Model.ext_decode_compressed h) ∧ offsetEven (RV64_Arch_Model.ext_decode_compressed h)

end LIFTRV64Sail.Sail_Bridge
