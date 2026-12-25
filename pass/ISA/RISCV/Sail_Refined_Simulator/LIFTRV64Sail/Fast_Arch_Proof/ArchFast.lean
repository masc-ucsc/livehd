/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: `Fast_Engine` refines `RV64_Arch_Model`

From `stepF_spec` (every arm, `FastPath.lean`) to the engine's runs, for every state with the invariant:
- `step_view`: one step of `Fast_Engine` keeps the invariant and is `RV64_Arch_Model`'s driver step on the view;
- `runN_view`: `n` steps of `runN` keep the invariant and are `n` steps of the driver loop on the view (`archLoop`,
  `LIFT.runByStep` on the driver step: the reference loop of the engines' contract), with the same stop and the same
  steps left;
- `loop_eq_runN`: the simulator's loop (the state's fields as arguments, `Fast_Engine.run`) is `runN`;
- `loopStats_loop`, `runStats_run`: the counting loop (`lift_run64 stats`) runs as the loop.
-/
import LIFTRV64Sail.Fast_Arch_Proof.FastPath

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV LIFTRV32Sail.Fast_Engine

/-- **`RV64_Arch_Model`'s driver loop** as the engines' contract states it: at most `n` driver steps, until HTIF reports
the end (`LIFT.runByStep` on the driver step, which is total). -/
def archLoop (n : Nat) (s : RV64_Arch_Model.Machine × Nat) : (RV64_Arch_Model.Machine × Nat) × Stop × Nat :=
  LIFT.runByStep (fun s => some (RV64_Arch_Model.driverStep s.1 s.2).2) (fun s => s.1.htif.done) n s

/-- **One step of `Fast_Engine`** keeps the invariant and is `RV64_Arch_Model`'s driver step on the view. -/
theorem step_view (m : M) (h : Inv m) :
    Inv (step m) ∧ view (step m) = (RV64_Arch_Model.driverStep (view m).1 (view m).2).2 := by
  have hs := stepF_spec m h
  unfold step
  revert hs
  cases stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | next pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨hi, hd.symm⟩
  | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    intro ⟨hi, hd⟩
    exact ⟨hi, hd.symm⟩

/-- HTIF's `done` as the fast path reads it is the view's. -/
theorem done_view (m : M) (h : Inv m) : m.k.hot.done = (view m).1.htif.done := by
  rw [h.hot]; rfl

/-- **`n` steps of `Fast_Engine` are `n` steps of `RV64_Arch_Model`'s driver loop on the view**, and keep the invariant. -/
theorem runN_view (n : Nat) (m : M) (h : Inv m) :
    Inv (runN n m).1 ∧ (view (runN n m).1, (runN n m).2) = archLoop n (view m) := by
  induction n generalizing m with
  | zero => exact ⟨h, rfl⟩
  | succ n ih =>
    obtain ⟨hinv, hst⟩ := step_view m h
    unfold runN archLoop LIFT.runByStep
    rw [done_view m h]
    split
    · exact ⟨h, rfl⟩
    · obtain ⟨h1, h2⟩ := ih (step m) hinv
      refine ⟨h1, ?_⟩
      rw [h2, hst]
      rfl

/-- **The simulator's loop** (the state's fields as arguments) is `runN` on the record. -/
theorem loop_eq_runN (n : Nat) (m : M) :
    loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n = runN n m := by
  induction n generalizing m with
  | zero => rfl
  | succ n ih =>
    unfold loop runN
    split
    · rfl
    · unfold step
      cases stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact ih ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact ih ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩

/-- `Fast_Engine.run` is `runN`. -/
theorem run_eq_runN (m : M) (n : Nat) : run m n = runN n m := loop_eq_runN n m

/-- **The counting loop runs as the loop**: its state, stop and steps left are the loop's. -/
theorem loopStats_loop : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) (slow : Nat),
    (fun r : M × Stop × Nat × Nat => (r.1, r.2.1, r.2.2.1))
        (loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n) =
      loop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    unfold loopStats loop
    split
    · rfl
    · cases stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        exact loopStats_loop n pc x pages minstret mcycle mtime mip minc cnt k slow
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        exact loopStats_loop n pc x pages minstret mcycle mtime mip minc cnt k (slow + 1)

/-- `Fast_Engine.runStats` runs as `Fast_Engine.run`. -/
theorem runStats_run (m : M) (n : Nat) :
    ((runStats m n).1, (runStats m n).2.1, (runStats m n).2.2.1) = run m n :=
  loopStats_loop n m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k 0

end LIFTRV64Sail.Fast_Arch_Proof
