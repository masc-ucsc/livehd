/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: `Fast_Engine` refines `RV32_Arch_Model`

The theorems of milestone M2.3 (kernel-only, gated in `LIFTRV32Sail/Audit.lean`):
- `Fast_Engine.step_view`: one step of `Fast_Engine` keeps the invariant and is `RV32_Arch_Model`'s driver step on the view;
- `Fast_Engine.runN_view`: `n` steps of `Fast_Engine` are `n` steps of `RV32_Arch_Model`'s driver loop (`archRunN`);
- `Fast_Engine.loop_eq_runN`: the simulator's loop (the state's fields as arguments) is `runN`;
- `Fast_Engine.run_init`: `Fast_Engine.run` (what `lift_run` calls) from the start state is `RV32_Arch_Model`'s driver loop from
  `RV32_Arch_Model.init`.
-/
import LIFTRV32Sail.Fast_Arch_Proof.FastPath
namespace LIFTRV32Sail.Fast_Engine
open LIFTRV32Sail LIFTRV Fast_Arch_Proof

/-- `RV32_Arch_Model`'s driver loop, as `Fast_Engine.runN` runs it: at most `n` steps, stopping when HTIF is done or
at a step `RV32_Arch_Model` does not model. -/
def archRunN : Nat → RV32_Arch_Model.Machine × Nat → (RV32_Arch_Model.Machine × Nat) × Stop × Nat
  | 0, s => (s, .fuel, 0)
  | n + 1, (a, c) =>
    if a.htif.done then ((a, c), .done, n + 1)
    else match RV32_Arch_Model.driverStep a c with
      | some s' => archRunN n s'
      | none => ((a, c), .unsupported, n + 1)

/-- One step of `Fast_Engine` is one step of `RV32_Arch_Model`'s driver on the view, and keeps the invariant. -/
theorem step_view (m : M) (h : Inv m) :
    (∀ m', step m = some m' → Inv m') ∧ (step m).map view = RV32_Arch_Model.driverStep (view m).1 (view m).2 := by
  have hs := stepF_spec m h
  unfold step
  revert hs
  cases stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | next pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨fun m' e => by cases e; exact hi, by rw [hd]; rfl⟩
  | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨fun m' e => by cases e; exact hi, by rw [hd]; rfl⟩
  | stop pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨_, hd⟩
    refine ⟨fun m' e => ?_, ?_⟩
    · simp at e
    · rw [hd]; rfl

/-- `n` steps of `Fast_Engine` are `n` steps of `RV32_Arch_Model`'s driver loop on the view. -/
theorem runN_view (n : Nat) (m : M) (h : Inv m) :
    (view (runN n m).1, (runN n m).2) = archRunN n (view m) := by
  induction n generalizing m with
  | zero => rfl
  | succ n ih =>
    obtain ⟨hinv, hst⟩ := step_view m h
    unfold runN archRunN
    have hdone : (view m).1.htif.done = m.k.htif.done := rfl
    rw [hdone]
    split
    · rfl
    · cases hs : step m with
      | none =>
        rw [hs] at hst
        simp only [Option.map_none] at hst
        rw [← hst]
      | some m' =>
        rw [hs] at hst
        simp only [Option.map_some] at hst
        rw [← hst]
        exact ih m' (hinv m' hs)

theorem fin_ne_stop {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {cnt : Bool} {k : K} {pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k'} :
    fin pc x pages minstret mcycle mtime mip cnt k ≠ .stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' := by
  unfold fin; split <;> simp

theorem slowF_stop {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k'}
    (h : slowF pc x pages minstret mcycle mtime mip minc cnt k = .stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    (⟨pc', x', pages', minstret', mcycle', mtime', mip', minc', cnt', k'⟩ : M) = ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := by
  unfold slowF at h
  split at h
  · simp only [R.stop.injEq] at h
    obtain ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩ := h
    rfl
  · simp at h

/-- A step that stops leaves the state as it was. -/
theorem stepF_stop (m : M) (pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k')
    (h : stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k =
      .stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    (⟨pc', x', pages', minstret', mcycle', mtime', mip', minc', cnt', k'⟩ : M) = m := by
  unfold stepF stepFM at h
  dsimp only [K.withMisa_self] at h
  split at h
  · generalize fastDecode (rd32 m.pages m.pc) (m.k.misa &&& 0x1000 != 0) = d at h
    cases d <;> dsimp only at h <;> (repeat' split at h) <;>
      first
      | exact absurd h fin_ne_stop
      | exact slowF_stop h
  · exact slowF_stop h

/-- The simulator's loop (the state's fields as arguments) is `runN` on the record. -/
theorem loop_eq_runN (n : Nat) (m : M) :
    loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n = runN n m := by
  induction n generalizing m with
  | zero => rfl
  | succ n ih =>
    unfold loop runN
    split
    · rfl
    · unfold step
      cases hs : stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact ih ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact ih ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | stop pc x pages minstret mcycle mtime mip minc cnt k =>
        have := stepF_stop m _ _ _ _ _ _ _ _ _ _ hs
        simp only
        rw [this]

/-! ## The start -/

theorem pagesOK_empty : PagesOK emptyPages := by
  refine ⟨Array.size_replicate, fun i hi => ?_⟩
  left; simp [emptyPages, Array.getElem_replicate]

/-- The start state satisfies the invariant, for pages in shape. -/
theorem init_inv (entry : UInt32) (tohost : Option UInt64) (pages : Pages) (hp : PagesOK pages) :
    Inv (init entry tohost pages) :=
  ⟨xOfArch_zero _, hp, rfl⟩

/-- `Fast_Engine`'s start state is `RV32_Arch_Model.init` on the pages' memory. -/
theorem view_init (entry : UInt32) (tohost : Option UInt64) (pages : Pages) :
    view (init entry tohost pages) = (RV32_Arch_Model.init entry.toBitVec (tohost.map (·.toBitVec)) (viewMem pages), 0) := by
  unfold init
  exact view_ofArch _ _ _ rfl (by decide) rfl rfl

/-- The simulator's run (`Fast_Engine.run`, what `lift_run` calls) from the start state is `RV32_Arch_Model`'s driver
loop from `RV32_Arch_Model.init`. -/
theorem run_init (entry : UInt32) (tohost : Option UInt64) (pages : Pages) (hp : PagesOK pages) (n : Nat) :
    (view (run (init entry tohost pages) n).1, (run (init entry tohost pages) n).2) =
      archRunN n (RV32_Arch_Model.init entry.toBitVec (tohost.map (·.toBitVec)) (viewMem pages), 0) := by
  unfold run
  rw [loop_eq_runN, runN_view n _ (init_inv entry tohost pages hp), view_init]

end LIFTRV32Sail.Fast_Engine
