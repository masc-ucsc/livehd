/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the contract of an instruction code

What every dispatch (`Step_Dispatch`, `Cache_Dispatch`, `Block_Dispatch`) needs from an instruction code
(`Instruction_Code/Code_Knob.lean`), stated once. The dispatches' theorems assume `Contract code` and nothing
else about the code; each code proves it once (`Instruction_Code/Hand_Arms_Sound.lean`,
`Instruction_Code/Generated_Arms_Sound.lean`), and every combination of a code and a dispatch has the
engine contract by instantiation (`EngineSound.lean`).

- `exec_result`: running the code with any continuations is `ExecResult.elim` of its direct result
  (`resultOf`). So the arms of the step, of the cache and of the block, which differ only in their
  continuations, run the same instruction, by construction.
- `result_miss`, `isUnknown_iff`: `miss` comes from the unknown instruction and from nothing else, and
  `isUnknownOf` tests for it.
- `store_ok`: a store changes the memory only in the word of its address, and keeps the pages well
  formed (`PagesOK`), so a decode cache stays right when it drops that word's entry.
- `step_spec`: the code's step (`stepOf`: `Fast_Engine`'s guards, fetch, the code's decoder and
  instruction, `Fast_Engine`'s end of a step and slow path) is `Arch_Model`'s driver step on the view and keeps
  `Fast_Engine`'s invariant (M2.3's `RSpec`).
-/
import LIFTRVSail.Instruction_Code.Code_Knob
import LIFTRVSail.Fast_Arch_Proof.Slow

namespace LIFTRVSail.Instruction_Code

open LIFTRVSail.Fast_Engine LIFTRVSail.Fast_Arch_Proof

/-- **The contract of an instruction code** (see the module's header). -/
structure Contract (code : CodeKnob) : Prop where
  exec_result : ∀ {β : Type} (d : DecodedOf code) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : UInt32 → UInt32 → β) (jump : UInt32 → β)
    (jumpWrite : UInt32 → UInt32 → UInt32 → β) (store : Pages → UInt32 → β) (slow miss : Unit → β),
    execOf code d pc x pages k next nextWrite jump jumpWrite store slow miss =
      (resultOf code d pc x pages k).elim next nextWrite jump jumpWrite store slow miss
  result_miss : ∀ (d : DecodedOf code) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K),
    resultOf code d pc x pages k = .miss ↔ d = unknownOf code
  isUnknown_iff : ∀ d : DecodedOf code, isUnknownOf code d = true ↔ d = unknownOf code
  store_ok : ∀ (d : DecodedOf code) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K)
    (pages' : Pages) (ea : UInt32), resultOf code d pc x pages k = .store pages' ea → PagesOK pages →
    PagesOK pages' ∧ ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem pages' y = viewMem pages y
  step_spec : ∀ m : M, Inv m →
    RSpec m (stepOf code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k)

/-- The step's arms are `elim` of the direct result (`exec_result` at the step's continuations). -/
theorem Contract.stepOf_eq {code : CodeKnob} (hc : Contract code) (pc : UInt32) (x : Array UInt32)
    (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) :
    stepOf code pc x pages minstret mcycle mtime mip minc cnt k =
      if noIrq mip k && ramOK k pc 3 then
        (resultOf code (decodeOf code (rd32 pages pc) k) pc x pages k).elim
          (fun _ => fin (pc + 4) x pages minstret mcycle mtime mip cnt k)
          (fun rd v => fin (pc + 4) (rset x rd v) pages minstret mcycle mtime mip cnt k)
          (fun t => fin t x pages minstret mcycle mtime mip cnt k)
          (fun t rd v => fin t (rset x rd v) pages minstret mcycle mtime mip cnt k)
          (fun pages' _ => fin (pc + 4) x pages' minstret mcycle mtime mip cnt k)
          (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
          (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
      else slowF pc x pages minstret mcycle mtime mip minc cnt k := by
  unfold stepOf
  rw [hc.exec_result]

/-! ## Alignment from the fast path's guards -/

theorem align_of_ramOK {k : K} {a mask : UInt32} (h : ramOK k a mask = true) : a &&& mask = 0 := by
  unfold ramOK at h
  simp only [Bool.and_eq_true, beq_iff_eq] at h
  exact h.1.1

theorem mod4_of_and3 {a : UInt32} (h : a &&& 3 = 0) : a.toNat % 4 = 0 := by
  have := congrArg UInt32.toNat h
  rw [UInt32.toNat_and] at this
  have e : (3 : UInt32).toNat = 2 ^ 2 - 1 := rfl
  rw [e, Nat.and_two_pow_sub_one_eq_mod] at this
  simpa using this

theorem mod2_of_and1 {a : UInt32} (h : a &&& 1 = 0) : a.toNat % 2 = 0 := by
  have := congrArg UInt32.toNat h
  rw [UInt32.toNat_and] at this
  have e : (1 : UInt32).toNat = 2 ^ 1 - 1 := rfl
  rw [e, Nat.and_two_pow_sub_one_eq_mod] at this
  simpa using this

end LIFTRVSail.Instruction_Code
