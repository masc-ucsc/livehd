/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the hand-written arms meet the contract

Kernel-only, gated in `LIFTRVSail/Audit.lean`.

- `stepOf_hand`: the hand code's step is `Fast_Engine.stepF`, by `rfl` (`handExec` is `stepF`'s arms with
  the ends of a step as continuations), so `step_spec` is M2.3's `stepF_spec`.
- `exec_result`, `result_miss`, `isUnknown_iff`: by cases on the decoded instruction.
- `store_ok`: SB, SH and SW on the fast path write their own word only (`wr8`, `wr16` at a 2-aligned
  address, `wr32` at a 4-aligned one) and keep the pages well formed.
-/
import LIFTRVSail.Instruction_Code.Contract
import LIFTRVSail.Fast_Arch_Proof.FastPath
import LIFTRVSail.Fast_Arch_Proof.Store

namespace LIFTRVSail.Instruction_Code

open LIFTRVSail.Fast_Engine LIFTRVSail.Fast_Arch_Proof

/-- **The hand code's step is `Fast_Engine.stepF`.** -/
theorem stepOf_hand (pc : UInt32) (x : Array UInt32) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) :
    stepOf .hand pc x pages minstret mcycle mtime mip minc cnt k =
      stepF pc x pages minstret mcycle mtime mip minc cnt k := rfl

theorem elim_ite {β : Type} (c : Prop) [Decidable c] (a b : ExecResult) (next : Unit → β)
    (nextWrite : UInt32 → UInt32 → β) (jump : UInt32 → β) (jumpWrite : UInt32 → UInt32 → UInt32 → β)
    (store : Pages → UInt32 → β) (slow miss : Unit → β) :
    (if c then a else b).elim next nextWrite jump jumpWrite store slow miss =
      if c then a.elim next nextWrite jump jumpWrite store slow miss
      else b.elim next nextWrite jump jumpWrite store slow miss := by
  split <;> rfl

theorem hand_exec_result {β : Type} (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : UInt32 → UInt32 → β) (jump : UInt32 → β)
    (jumpWrite : UInt32 → UInt32 → UInt32 → β) (store : Pages → UInt32 → β) (slow miss : Unit → β) :
    handExec d pc x pages k next nextWrite jump jumpWrite store slow miss =
      (resultOf .hand d pc x pages k).elim next nextWrite jump jumpWrite store slow miss := by
  cases d <;> simp only [resultOf, execOf, handExec, elim_ite] <;> rfl

theorem hand_result_miss (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K) :
    resultOf .hand d pc x pages k = .miss ↔ d = .slow := by
  cases d <;> simp only [resultOf, execOf, handExec] <;> (repeat' split) <;> simp

/-! ## Stores on the fast path write their own word -/

theorem wr8_word_ok (pages : Pages) (hp : PagesOK pages) (ea : UInt32) (v : UInt8) :
    PagesOK (wr8 pages ea v) ∧ ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem (wr8 pages ea v) y = viewMem pages y :=
  ⟨pagesOK_wr8 _ hp _ _, fun y hy => by
    rw [viewMem_wr8 _ hp]; exact LIFT.Mem.write_other _ _ _ _ (by omega)⟩

theorem wr16_word_ok (pages : Pages) (hp : PagesOK pages) (k : K) (ea : UInt32) (v : UInt32)
    (hr : ramOK k ea 1 = true) :
    PagesOK (wr16 pages ea v) ∧ ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem (wr16 pages ea v) y = viewMem pages y := by
  have ha := mod2_of_and1 (align_of_ramOK hr)
  exact ⟨pagesOK_wr16 _ hp _ ha _, fun y hy => by
    rw [viewMem_wr16 _ hp _ ha]; exact writeBytes_other _ _ _ _ _ (by omega)⟩

theorem wr32_word_ok (pages : Pages) (hp : PagesOK pages) (k : K) (ea : UInt32) (v : UInt32)
    (hr : ramOK k ea 3 = true) :
    PagesOK (wr32 pages ea v) ∧ ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem (wr32 pages ea v) y = viewMem pages y := by
  have ha := mod4_of_and3 (align_of_ramOK hr)
  exact ⟨pagesOK_wr32 _ hp _ ha _, fun y hy => by
    rw [viewMem_wr32 _ hp _ ha]; exact writeBytes_other _ _ _ _ _ (by omega)⟩

theorem hand_store_ok (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K)
    (pages' : Pages) (ea : UInt32)
    (h : resultOf .hand d pc x pages k = .store pages' ea) (hp : PagesOK pages) :
    PagesOK pages' ∧ ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem pages' y = viewMem pages y := by
  cases d <;> simp only [resultOf, execOf, handExec] at h <;> (repeat' split at h) <;>
    (try simp only [reduceCtorEq] at h) <;> (try simp only [ExecResult.store.injEq] at h) <;>
    obtain ⟨rfl, rfl⟩ := h
  · exact wr8_word_ok _ hp _ _
  · exact wr16_word_ok _ hp _ _ _ ‹_›
  · exact wr32_word_ok _ hp _ _ _ ‹_›

/-- **The hand-written arms meet the contract.** -/
theorem handContract : Contract .hand where
  exec_result d pc x pages k next nextWrite jump jumpWrite store slow miss :=
    hand_exec_result d pc x pages k next nextWrite jump jumpWrite store slow miss
  result_miss d pc x pages k := hand_result_miss d pc x pages k
  isUnknown_iff d := by cases d <;> simp [isUnknownOf, unknownOf]
  store_ok d pc x pages k pages' ea h hp := hand_store_ok d pc x pages k pages' ea h hp
  step_spec m h := by
    rw [stepOf_hand]
    exact stepF_spec m h

end LIFTRVSail.Instruction_Code
