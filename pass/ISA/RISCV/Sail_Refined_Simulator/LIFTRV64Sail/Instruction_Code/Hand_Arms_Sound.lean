/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the hand-written arms meet the contract

RV32's `Instruction_Code/Hand_Arms_Sound.lean` at RV64. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`.

- `stepOf_hand`: the hand code's step is `Fast_Engine.stepF`, by `rfl` (`handExec` is `stepF`'s arms with the ends
  of a step as continuations), so the contract's `step_spec` is `Fast_Arch_Proof.stepF_spec`.
- `hand_exec_result`, `hand_result_miss`: by cases on the decoded instruction (the contract's `exec_result`,
  `result_miss`; `isUnknown_iff` is by cases too).
- `hand_store_ok`: SB, SH, SW and SD on the fast path write only the bytes `[pa, pa + n)` of their physical address
  `pa` (`wr8`; `wr16`, `wr32`, `wr64` at an address aligned to their size, which `ramOK` checks), all in the
  8-byte-aligned word of `pa`, and keep the pages well formed (the contract's `store_ok`, for every decoded
  instruction).
- `handContract`: the hand-written arms meet the contract.
-/
import LIFTRV64Sail.Instruction_Code.Contract
import LIFTRV64Sail.Fast_Arch_Proof.FastPath

namespace LIFTRV64Sail.Instruction_Code

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof LIFTRV32Sail.Fast_Arch_Proof

/-- **The hand code's step is `Fast_Engine.stepF`.** -/
theorem stepOf_hand (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) :
    stepOf .hand pc x pages minstret mcycle mtime mip minc cnt k =
      stepF pc x pages minstret mcycle mtime mip minc cnt k := rfl

theorem elim_ite {β : Type} (c : Prop) [Decidable c] (a b : ExecResult) (next : Unit → β)
    (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β) (jumpWrite : UInt64 → Reg → UInt64 → β)
    (store : Pages → UInt64 → β) (slow miss : Unit → β) :
    (if c then a else b).elim next nextWrite jump jumpWrite store slow miss =
      if c then a.elim next nextWrite jump jumpWrite store slow miss
      else b.elim next nextWrite jump jumpWrite store slow miss := by
  split <;> rfl

theorem hand_exec_result {β : Type} (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β)
    (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β) (slow miss : Unit → β) :
    handExec d pc x pages k next nextWrite jump jumpWrite store slow miss =
      (resultOf .hand d pc x pages k).elim next nextWrite jump jumpWrite store slow miss := by
  cases d <;> simp only [resultOf, execOf, handExec, elim_ite] <;> rfl

theorem hand_result_miss (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K) :
    resultOf .hand d pc x pages k = .miss ↔ d = .slow := by
  cases d <;> simp only [resultOf, execOf, handExec] <;> (repeat' split) <;> simp

/-! ## Stores on the fast path write their own 8-byte word -/

/-- The bytes `[a, a + n)` of an access aligned to its size `n` (2, 4 or 8) lie in the 8-byte word of `a`. -/
theorem dword_of_range {a y n : Nat} (hn : n = 2 ∨ n = 4 ∨ n = 8) (ha : a % n = 0) (hy : a ≤ y ∧ y < a + n) :
    y / 8 = a / 8 := by
  rcases hn with rfl | rfl | rfl <;> omega

theorem wr8_word_ok (pages : Pages) (hp : PagesOK pages) (h : Hot) (pa : UInt64) (v : UInt8)
    (hr : ramOK h pa 0 = true) :
    PagesOK (wr8 pages pa.toUInt32 v) ∧ ∀ y, y / 8 ≠ pa.toNat / 8 → byteAt (wr8 pages pa.toUInt32 v) y = byteAt pages y := by
  have h32 := toUInt32_of_ramOK hr
  refine ⟨pagesOK_wr8 _ hp _ _, fun y hy => ?_⟩
  rw [byteAt_wr8 _ hp]
  rw [ite_eq_right (by rw [h32]; intro e; subst e; exact hy rfl)]

theorem wr16_word_ok (pages : Pages) (hp : PagesOK pages) (h : Hot) (pa : UInt64) (v : UInt32)
    (hr : ramOK h pa 1 = true) :
    PagesOK (wr16 pages pa.toUInt32 v) ∧ ∀ y, y / 8 ≠ pa.toNat / 8 → byteAt (wr16 pages pa.toUInt32 v) y = byteAt pages y := by
  obtain ⟨ha, -, h32⟩ := ramOK_al h pa 1 2 (Or.inr (Or.inl ⟨rfl, rfl⟩)) hr
  refine ⟨pagesOK_wr16 _ hp _ _, fun y hy => ?_⟩
  apply UInt8.toBitVec_inj.mp
  rw [byteAt_wr16 _ hp _ (by rw [h32]; exact ha), ite_eq_right]
  rw [h32]; intro hy'
  exact hy (dword_of_range (by decide) ha hy')

theorem wr32_word_ok (pages : Pages) (hp : PagesOK pages) (h : Hot) (pa : UInt64) (v : UInt32)
    (hr : ramOK h pa 3 = true) :
    PagesOK (wr32 pages pa.toUInt32 v) ∧ ∀ y, y / 8 ≠ pa.toNat / 8 → byteAt (wr32 pages pa.toUInt32 v) y = byteAt pages y := by
  obtain ⟨ha, -, h32⟩ := ramOK_al h pa 3 4 (Or.inr (Or.inr (Or.inl ⟨rfl, rfl⟩))) hr
  refine ⟨pagesOK_wr32 _ hp _ _, fun y hy => ?_⟩
  apply UInt8.toBitVec_inj.mp
  rw [byteAt_wr32 _ hp _ (by rw [h32]; exact ha), ite_eq_right]
  rw [h32]; intro hy'
  exact hy (dword_of_range (by decide) ha hy')

theorem wr64_word_ok (pages : Pages) (hp : PagesOK pages) (h : Hot) (pa : UInt64) (v : UInt64)
    (hr : ramOK h pa 7 = true) :
    PagesOK (wr64 pages pa.toUInt32 v) ∧ ∀ y, y / 8 ≠ pa.toNat / 8 → byteAt (wr64 pages pa.toUInt32 v) y = byteAt pages y := by
  obtain ⟨ha, -, h32⟩ := ramOK_al h pa 7 8 (Or.inr (Or.inr (Or.inr ⟨rfl, rfl⟩))) hr
  refine ⟨pagesOK_wr64 _ hp _ _, fun y hy => ?_⟩
  apply UInt8.toBitVec_inj.mp
  rw [byteAt_wr64 _ hp _ (by rw [h32]; exact ha), ite_eq_right]
  rw [h32]; intro hy'
  exact hy (dword_of_range (by decide) ha hy')

/-- **A store of the hand code writes its own 8-byte word**, for every decoded instruction. -/
theorem hand_store_ok (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K) (pages' : Pages) (ea : UInt64)
    (h : resultOf .hand d pc x pages k = .store pages' ea) (hp : PagesOK pages) :
    PagesOK pages' ∧ ∀ y, y / 8 ≠ ea.toNat / 8 → byteAt pages' y = byteAt pages y := by
  cases d <;> simp only [resultOf, execOf, handExec] at h <;> (repeat' split at h) <;>
    (try simp only [reduceCtorEq] at h) <;> (try simp only [ExecResult.store.injEq] at h) <;>
    obtain ⟨rfl, rfl⟩ := h
  · exact wr8_word_ok _ hp _ _ _ ‹_›
  · exact wr16_word_ok _ hp _ _ _ ‹_›
  · exact wr32_word_ok _ hp _ _ _ ‹_›
  · exact wr64_word_ok _ hp _ _ _ ‹_›

/-- **The hand-written arms meet the contract.** -/
theorem handContract : Contract .hand where
  exec_result d pc x pages k next nextWrite jump jumpWrite store slow miss :=
    hand_exec_result d pc x pages k next nextWrite jump jumpWrite store slow miss
  result_miss d pc x pages k := hand_result_miss d pc x pages k
  isUnknown_iff d := by cases d <;> simp [isUnknownOf, unknownOf]
  store_ok w pc x pages k pages' ea h hp := hand_store_ok _ pc x pages k pages' ea h hp
  step_spec m h := by
    rw [stepOf_hand]
    exact stepF_spec m h

end LIFTRV64Sail.Instruction_Code
