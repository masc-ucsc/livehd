/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the step dispatch, proved once for any code with the contract

RV32's `Step_Dispatch/Sound.lean` at RV64. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`.

- `stepOf_next_k`: a code's step that ends on the fast path (`.next`) leaves `k`, so HTIF's `done`, unchanged: every
  retiring continuation is `Fast_Engine.fin`, which keeps `k`, and only the slow path changes it (it ends in
  `.nextS`). (The cache and the block test `done` only after slow steps because of this.)
- `step_view`: a code's step on the record is `RV64_Arch_Model`'s driver step on the view and keeps `Fast_Engine`'s
  invariant (the contract's `step_spec`).
- `loop_eq`: the loop on the state's fields is LIFT's `runByStep` on the record step.
- `loop_hand`, `loop_generated`: the loop is `Fast_Engine.loop` for the hand code and `Generated_Engine.genLoop` for
  the generated code (so `fast` and `generated` are its instances).

RV64's driver step is total, so no step stops: RV32's `stepOf_stop` has no counterpart, and `loop_eq` needs no
contract.
-/
import LIFTRV64Sail.Step_Dispatch.Step
import LIFTRV64Sail.Instruction_Code.Contract
import LIFTRV64Sail.Instruction_Code.Generated_Arms_Sound

namespace LIFTRV64Sail.Step_Dispatch

open LIFT LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof LIFTRV64Sail.Instruction_Code

/-! ## A fast step keeps `k` -/

theorem fin_next_k {pc : UInt64} {x : Regs} {pages : Pages} {minstret mcycle mtime mip : UInt64}
    {cnt : Bool} {k : K} {pc' : UInt64} {x' : Regs} {pages' : Pages}
    {minstret' mcycle' mtime' mip' : UInt64} {minc' cnt' : Bool} {k' : K}
    (h : fin pc x pages minstret mcycle mtime mip cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k := by
  cases cnt
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm

theorem slowF_ne_next {pc : UInt64} {x : Regs} {pages : Pages} {minstret mcycle mtime mip : UInt64}
    {minc cnt : Bool} {k : K} {pc' : UInt64} {x' : Regs} {pages' : Pages}
    {minstret' mcycle' mtime' mip' : UInt64} {minc' cnt' : Bool} {k' : K} :
    slowF pc x pages minstret mcycle mtime mip minc cnt k ≠ .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' := by
  unfold slowF
  intro h
  cases h

/-- **A step of any code on the fast path leaves `k` unchanged.** -/
theorem stepOf_next_k {code : CodeKnob} (hc : Contract code) {pc : UInt64} {x : Regs} {pages : Pages}
    {minstret mcycle mtime mip : UInt64} {minc cnt : Bool} {k : K} {pc' : UInt64}
    {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' mip' : UInt64} {minc' cnt' : Bool}
    {k' : K}
    (h : stepOf code pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k := by
  rw [hc.stepOf_eq] at h
  split at h
  · split at h
    · generalize resultOf code (decodeOf code (rd32 pages (xlF k.hot pages pc).toUInt32) k) pc x pages k = r at h
      cases r <;> simp only [ExecResult.elim] at h <;> first | exact fin_next_k h | exact absurd h slowF_ne_next
    · exact absurd h slowF_ne_next
  · exact absurd h slowF_ne_next

/-! ## The step on the record, and the loop -/

/-- **A code's step is one step of `RV64_Arch_Model`'s driver on the view, and keeps the invariant.** -/
theorem step_view {code : CodeKnob} (hc : Contract code) (m : M) (h : Inv m) :
    (∀ m', step code m = some m' → Inv m') ∧
      (step code m).map view = some (RV64_Arch_Model.driverStep (view m).1 (view m).2).2 := by
  have hs := hc.step_spec m h
  unfold step
  revert hs
  cases stepOf code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | next pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨fun m' e => by cases e; exact hi, by rw [hd]; rfl⟩
  | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨fun m' e => by cases e; exact hi, by rw [hd]; rfl⟩

/-- **The loop on the state's fields is LIFT's `runByStep` on the record step.** -/
theorem loop_eq (code : CodeKnob) : ∀ (n : Nat) (m : M),
    loop code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n =
      runByStep (step code) (fun m => m.k.hot.done) n m
  | 0, _ => rfl
  | n + 1, m => by
    simp only [loop, runByStep]
    split
    · rfl
    · unfold step
      cases stepOf code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact loop_eq code n ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact loop_eq code n ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩

/-- The run from a record is `runByStep` on the record step. -/
theorem run_eq_runByStep (code : CodeKnob) (m : M) (n : Nat) :
    run code m n = runByStep (step code) (fun m => m.k.hot.done) n m :=
  loop_eq code n m

/-! ## The instances: `fast`'s and `generated`'s own loops -/

/-- **For the hand code the loop is `Fast_Engine.loop`.** -/
theorem loop_hand : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K),
    loop .hand pc x pages minstret mcycle mtime mip minc cnt k n =
      Fast_Engine.loop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k => by
    simp only [loop, Fast_Engine.loop, stepOf_hand]
    split
    · rfl
    · cases stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k => exact loop_hand n _ _ _ _ _ _ _ _ _ _
      | nextS pc x pages minstret mcycle mtime mip minc cnt k => exact loop_hand n _ _ _ _ _ _ _ _ _ _

/-- **For the generated code the loop is `Generated_Engine.genLoop`.** -/
theorem loop_generated : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K),
    loop .generated pc x pages minstret mcycle mtime mip minc cnt k n =
      Generated_Engine.genLoop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k => by
    simp only [loop, Generated_Engine.genLoop, stepOf_generated]
    split
    · rfl
    · cases Generated_Engine.genStepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k => exact loop_generated n _ _ _ _ _ _ _ _ _ _
      | nextS pc x pages minstret mcycle mtime mip minc cnt k => exact loop_generated n _ _ _ _ _ _ _ _ _ _

theorem run_hand (m : M) (n : Nat) : run .hand m n = Fast_Engine.run m n :=
  loop_hand n _ _ _ _ _ _ _ _ _ _

theorem run_generated (m : M) (n : Nat) : run .generated m n = Generated_Engine.genRun m n :=
  loop_generated n _ _ _ _ _ _ _ _ _ _

end LIFTRV64Sail.Step_Dispatch
