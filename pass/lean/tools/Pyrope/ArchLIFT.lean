import Pyrope.Arch
import LIFT.RTL

/-!
# LIFT's references as the architecture

`Pyrope.Arch` states the architecture claim for any `Isa` (a step and an end test). LIFT's ISA
references (`LIFT.IsaRef`: `RV32_Arch_Model`, `RV64_Arch_Model` and the others a profile gives) have
the same two fields. This file makes a reference an `Isa` and shows that the trace is LIFT's own
record of the reference's run, so the claim reads in LIFT's terms.

- `ofRef R`: the reference's `step` and `done` as an `Isa`.
- `state_ofRef`, `trace_ofRef`: the state after `k` steps is the state of LIFT's loop
  (`IsaRef.runN`), and the trace is `IsaRef.trace`.
- `arch_run_ref`: `arch_run` for a reference: what a pipeline's retiring tokens showed is LIFT's
  record of the first steps of the reference's run, as many as tokens retired.

Mathlib-free, no ISA.
-/

namespace Pyrope.Arch

open LIFT

variable {Ref β : Type}

/-- A LIFT reference as an architecture. -/
def ofRef (R : IsaRef Ref) : Isa Ref := ⟨R.step, R.done⟩

theorem runN_succ_some (R : IsaRef Ref) {r r' : Ref} (hd : R.done r = false)
    (hs : R.step r = some r') (j : Nat) : R.runN (j + 1) r = R.runN j r' := by
  simp [IsaRef.runN, runByStep, hd, hs]

theorem runN_succ_stop (R : IsaRef Ref) {r : Ref} (h : (ofRef R).next? r = none) (j : Nat) :
    R.runN (j + 1) r = (r, (R.runN (j + 1) r).2.1, j + 1) ∧ (R.runN (j + 1) r).2.1 ≠ .fuel := by
  simp only [ofRef, Isa.next?] at h
  by_cases hd : R.done r = true
  · simp [IsaRef.runN, runByStep, hd]
  · have hs : R.step r = none := by simpa [hd] using h
    simp [IsaRef.runN, runByStep, hd, hs]

/-- LIFT's record after a step taken: the step's record, then the record from the next state. -/
theorem trace_some (R : IsaRef Ref) (rec : Ref → List β) {r r' : Ref} (hd : R.done r = false)
    (hs : R.step r = some r') : ∀ k, R.trace rec r (k + 1) = rec r ++ R.trace rec r' k
  | 0 => by
    simp [IsaRef.trace, IsaRef.runN, runByStep, hd, hs]
  | k + 1 => by
    have ih := trace_some R rec hd hs k
    rw [IsaRef.trace, ih, IsaRef.trace, runN_succ_some R hd hs (k + 1), runN_succ_some R hd hs k,
      List.append_assoc]

/-- LIFT's record from a state where the reference stops is empty. -/
theorem trace_stop (R : IsaRef Ref) (rec : Ref → List β) {r : Ref} (h : (ofRef R).next? r = none) :
    ∀ k, R.trace rec r k = []
  | 0 => rfl
  | k + 1 => by
    rw [IsaRef.trace, trace_stop R rec h k, if_neg (runN_succ_stop R h k).2]
    rfl

/-- **LIFT's loop and the `Isa` take the same steps**: after `k` steps from `r`, LIFT's state is
`Isa.state`'s and LIFT's record (`IsaRef.trace`) is `Isa.trace`. -/
theorem runN_ofRef (R : IsaRef Ref) (rec : Ref → List β) :
    ∀ (k : Nat) (r : Ref), (R.runN k r).1 = (ofRef R).state r k ∧
      R.trace rec r k = (ofRef R).trace rec r k
  | 0, _ => ⟨rfl, rfl⟩
  | k + 1, r => by
    cases hn : (ofRef R).next? r with
    | none =>
      refine ⟨?_, ?_⟩
      · rw [(runN_succ_stop R hn k).1, Isa.state.eq_2, hn]
      · rw [trace_stop R rec hn, Isa.trace.eq_2, hn]
    | some r' =>
      have hd : R.done r = false := by
        cases h : R.done r
        · rfl
        · simp [ofRef, Isa.next?, h] at hn
      have hs : R.step r = some r' := by simpa [ofRef, Isa.next?, hd] using hn
      obtain ⟨ih1, ih2⟩ := runN_ofRef R rec k r'
      refine ⟨?_, ?_⟩
      · rw [runN_succ_some R hd hs, ih1, Isa.state.eq_2, hn]
      · rw [trace_some R rec hd hs, ih2, Isa.trace.eq_2, hn]

/-- **The retired tokens are the steps of a LIFT reference.** `arch_run` with a LIFT reference as
the architecture: what the retiring tokens showed over cycles `R .. n-1` is LIFT's record
(`IsaRef.trace`) of the reference's run from the state at cycle `R`, over as many steps as tokens
retired, and the state at cycle `n` is the state of LIFT's loop after those steps. -/
theorem arch_run_ref {I S O : Type} {M : Model I S O} (Rf : IsaRef Ref) (rec : Ref → List β)
    (α : S → Ref) (retires : I → S → Bool) (shows : I → S → List β) {i : Nat → I} {s : S}
    {R n : Nat} (hn : R ≤ n)
    (h : ∀ k, R ≤ k → k < n →
      ArchOK (ofRef Rf) rec α retires shows (i k) (M.after i s k) (M.after i s (k + 1))) :
    M.catFrom shows i s R n = Rf.trace rec (α (M.after i s R)) (retired M retires i s R n) ∧
      α (M.after i s n) = (Rf.runN (retired M retires i s R n) (α (M.after i s R))).1 := by
  obtain ⟨h1, h2⟩ := arch_run (ofRef Rf) rec α retires shows hn h
  obtain ⟨e1, e2⟩ := runN_ofRef Rf rec (retired M retires i s R n) (α (M.after i s R))
  exact ⟨by rw [h1, e2], by rw [h2, e1]⟩

end Pyrope.Arch
