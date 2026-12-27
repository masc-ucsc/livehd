/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the logging run ends where the run ends

A driver writes a commit log with `IsaEngine.logRun` (`Engine.lean`): the engine's steps one at a time
(`runStats s 1`), each step's line handed to `emit`, a structural loop on its fuel (`logLoop`). It is a second loop
next to the engine's own `run`, so the contract (`SoundWith`), which speaks of `run`, does not cover it by itself.

`IsaEngine.SoundWith.logRun_eq`: for an engine with the contract, from a state with the invariant, **whenever
`logRun` returns** (in `IO`: no `emit` raised an error), its state has the invariant and its view, stop reason and steps
left are the reference's loop's (`IsaRef.runN`), as `run`'s are. The proof follows the loop: each step is `run s 1`
(the contract's `stats`), which keeps the invariant and is one step of the reference on the view (the contract's
`run` at fuel 1: a step, the end, or a step the engine does not model); `emit` returns `Unit`, so the state the loop
goes on with does not depend on it. `SoundWith.logRun_load`: the same from the engine's loaded state.
-/
import LIFT.Engine

namespace LIFT

/-- A bind in `IO` that returns: its first action returned, and so did the continuation. -/
theorem io_bind_ok {α β : Type} (x : IO α) (f : α → IO β) (w : Void IO.RealWorld) (r : β) (w' : Void IO.RealWorld)
    (h : (x >>= f) w = .ok r w') : ∃ (u : α) (w1 : Void IO.RealWorld), x w = .ok u w1 ∧ f u w1 = .ok r w' := by
  change EST.bind x f w = .ok r w' at h
  unfold EST.bind at h
  split at h
  · rename_i u w1 hx; exact ⟨u, w1, hx, h⟩
  · cases h

/-- `pure` in `IO`. -/
theorem io_pure_ok {α : Type} (a : α) (w : Void IO.RealWorld) (r : α) (w' : Void IO.RealWorld)
    (h : (pure a : IO α) w = .ok r w') : r = a := by
  change EST.pure a w = .ok r w' at h
  unfold EST.pure at h
  cases h; rfl

/-- One step of the reference's loop: the end, a step, or a step it does not model; and the loop's next fuel. -/
theorem runN_succ {Ref : Type} (R : IsaRef Ref) (n : Nat) (r : Ref) :
    R.runN (n + 1) r = if R.done r then (r, .done, n + 1) else match R.step r with
      | some r' => R.runN n r'
      | none => (r, .unsupported, n + 1) := rfl

/-- **The logging loop ends where the reference's loop ends**, whenever it returns. -/
theorem IsaEngine.SoundWith.logLoop_eq {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (h : E.SoundWith R Inv) (emit : String → IO Unit) :
    ∀ (n : Nat) (s : σ) (cs : Counters) (w : Void IO.RealWorld) (r : (σ × Stop × Nat) × Counters)
      (w' : Void IO.RealWorld), Inv s → E.logLoop emit s n cs w = .ok r w' →
      Inv r.1.1 ∧ (E.view r.1.1, r.1.2) = R.runN n (E.view s)
  | 0, s, cs, w, r, w', hs, hl => by
    have := io_pure_ok _ _ _ _ hl
    subst this
    exact ⟨hs, rfl⟩
  | n + 1, s, cs, w, r, w', hs, hl => by
    have hst := h.stats s 1
    obtain ⟨hinv1, hv1⟩ := h.run s hs 1
    rw [← hst] at hinv1 hv1
    unfold IsaEngine.logLoop at hl
    generalize hR : E.runStats s 1 = X at hl hinv1 hv1
    obtain ⟨⟨s', st, k⟩, c⟩ := X
    simp only at hinv1 hv1
    simp only [IsaRef.runN, runByStep] at hv1
    rw [runN_succ]
    by_cases hd : R.done (E.view s) = true
    · simp only [hd, ↓reduceIte] at hv1 ⊢
      obtain ⟨e1, e2⟩ := Prod.mk.inj hv1
      obtain ⟨e2, -⟩ := Prod.mk.inj e2
      subst e2
      simp only at hl
      have := io_pure_ok _ _ _ _ hl
      subst this
      exact ⟨hinv1, by rw [e1]⟩
    · simp only [hd, Bool.false_eq_true, ↓reduceIte] at hv1 ⊢
      cases hn : R.step (E.view s) with
      | none =>
        rw [hn] at hv1
        simp only at hv1 ⊢
        obtain ⟨e1, e2⟩ := Prod.mk.inj hv1
        obtain ⟨e2, -⟩ := Prod.mk.inj e2
        subst e2
        simp only at hl
        have := io_pure_ok _ _ _ _ hl
        subst this
        exact ⟨hinv1, by rw [e1]⟩
      | some r1 =>
        rw [hn] at hv1
        simp only at hv1 ⊢
        obtain ⟨e1, e2⟩ := Prod.mk.inj hv1
        obtain ⟨e2, -⟩ := Prod.mk.inj e2
        subst e2
        simp only at hl
        have hl2 : ∃ w1, E.logLoop emit s' n (addCounters cs c) w1 = .ok r w' := by
          cases hc : E.commitLine s s' with
          | some l =>
            rw [hc] at hl
            obtain ⟨u, w1, -, h2⟩ := io_bind_ok _ _ w r w' hl
            exact ⟨w1, h2⟩
          | none => rw [hc] at hl; exact ⟨w, hl⟩
        obtain ⟨w1, hl2⟩ := hl2
        have ih := h.logLoop_eq emit n s' (addCounters cs c) w1 r w' hinv1 hl2
        exact ⟨ih.1, by rw [ih.2, e1]⟩

/-- **The logging run ends where the run ends**: for an engine with the contract, from a state with the invariant,
whenever `logRun` returns, its state has the invariant, and its view, stop reason and steps left are the reference's
loop's, as `run`'s are (`SoundWith.run`). -/
theorem IsaEngine.SoundWith.logRun_eq {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (h : E.SoundWith R Inv) (emit : String → IO Unit) (s : σ) (hs : Inv s) (n : Nat) (w : Void IO.RealWorld)
    (r : (σ × Stop × Nat) × Counters) (w' : Void IO.RealWorld) (hl : E.logRun emit s n w = .ok r w') :
    Inv r.1.1 ∧ (E.view r.1.1, r.1.2) = R.runN n (E.view s) := by
  have hst := h.stats s 0
  obtain ⟨hinv0, hv0⟩ := h.run s hs 0
  rw [← hst] at hinv0 hv0
  unfold IsaEngine.logRun at hl
  generalize hR : E.runStats s 0 = X at hl hinv0 hv0
  obtain ⟨⟨s0, st0, k0⟩, c0⟩ := X
  simp only at hl hinv0 hv0
  have e0 : E.view s0 = E.view s := (Prod.mk.inj hv0).1
  rw [← e0]
  exact h.logLoop_eq emit n s0 c0 w r w' hinv0 hl

/-- **The logging run from a loaded state is the reference's loop from its start**, whenever it returns. -/
theorem IsaEngine.SoundWith.logRun_load {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (h : E.SoundWith R Inv) (emit : String → IO Unit) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (E.load img tohost)) (n : Nat) (w : Void IO.RealWorld) (r : (σ × Stop × Nat) × Counters)
    (w' : Void IO.RealWorld) (hr : E.logRun emit (E.load img tohost) n w = .ok r w') :
    (E.view r.1.1, r.1.2) = R.runN n (R.start img tohost) := by
  rw [(h.logRun_eq emit _ hl n w r w' hr).2, h.load]

end LIFT
