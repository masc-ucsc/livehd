import Pyrope.Window

/-!
# An architecture refined by a pipeline

Pyrope's page names the claim: the tokens which leave the write-back point of `inst`, in order, are
the steps of an architecture's function. This file states it for any unit and any architecture.

- `Isa A`: an architecture, as LIFT's references give one (`LIFT.IsaRef`'s `step` and `done`): from
  an architectural state, the next one (`none` for a step it does not model) and whether the program
  has ended. `Isa.trace P rec a k` is the record `rec` of each state a step is taken from, over the
  first `k` steps from `a` (as `LIFT.IsaRef.trace`; `ArchLIFT.lean` proves the two equal);
  `Isa.state P a k` the state after them.
- `isaSpec P rec`: the architecture as a channel spec (`HDLProof.Theory.Spec`) with one channel:
  each event is one step, and presents the record of the state it is taken from.
- `ArchOK P rec α retires shows`: one cycle of a pipeline against the architecture. `α s` is the
  architectural state the retired tokens left; `retires x s` says a token leaves the write-back
  point in this cycle, and `shows x s` is what that token shows (its commit record). A retiring
  token is one step from `α s` to `α` of the next state, and shows the step's record; a cycle with
  no retiring token keeps the state and shows nothing.
- `arch_refines`: when every cycle from reset to `n` meets `ArchOK`, the pipeline refines the
  architecture up to stuttering (HDLProof's `Exec.Refines`).
- `arch_run`: over cycles `R .. n-1`, what the retiring tokens showed, in order, is the
  architecture's trace over as many steps as tokens retired, from the state at cycle `R`; the state
  at cycle `n` is the architecture's after those steps.

A pipeline that retires nothing meets `ArchOK` trivially, so this goes with a progress theorem
(`Pyrope.Progress`). Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Arch

open HDLProof.Theory

/-- An architecture: its step (`none`: a step it does not model) and when the program has ended. -/
structure Isa (A : Type) where
  step : A → Option A
  done : A → Bool

variable {A β : Type}

/-- The step the architecture takes from `a`, if it takes one. -/
def Isa.next? (P : Isa A) (a : A) : Option A := if P.done a then none else P.step a

/-- The records of the first `k` steps from `a`. -/
def Isa.trace (P : Isa A) (rec : A → List β) : A → Nat → List β
  | _, 0 => []
  | a, k + 1 => match P.next? a with
    | some a' => rec a ++ Isa.trace P rec a' k
    | none => []

/-- The state after the first `k` steps from `a` (it stays once the architecture stops). -/
def Isa.state (P : Isa A) : A → Nat → A
  | a, 0 => a
  | a, k + 1 => match P.next? a with
    | some a' => Isa.state P a' k
    | none => a

/-- One more step at the end of the trace, when the architecture takes it. -/
theorem Isa.trace_succ (P : Isa A) (rec : A → List β) :
    ∀ (a : A) (k : Nat) (a' : A), P.next? (P.state a k) = some a' →
      P.trace rec a (k + 1) = P.trace rec a k ++ rec (P.state a k) ∧ P.state a (k + 1) = a'
  | a, 0, a', h => by
    simp only [Isa.state] at h
    simp [Isa.trace, Isa.state, h]
  | a, k + 1, a', h => by
    cases ha : P.next? a with
    | none => simp [Isa.state, ha] at h
    | some b =>
      simp only [Isa.state, ha] at h
      obtain ⟨h1, h2⟩ := Isa.trace_succ P rec b k a' h
      have e1 : P.trace rec a (k + 1 + 1) = rec a ++ P.trace rec b (k + 1) := by
        rw [Isa.trace.eq_2, ha]
      have e2 : P.trace rec a (k + 1) = rec a ++ P.trace rec b k := by
        rw [Isa.trace.eq_2, ha]
      have e3 : P.state a (k + 1) = P.state b k := by
        rw [Isa.state.eq_2, ha]
      have e4 : P.state a (k + 1 + 1) = P.state b (k + 1) := by
        rw [Isa.state.eq_2, ha]
      rw [e1, e2, e3, e4, h1, h2, List.append_assoc]
      exact ⟨rfl, rfl⟩

/-- **The architecture as a channel spec**: one channel; an event is one step and presents the
record of the state it is taken from. -/
def isaSpec (P : Isa A) (rec : A → List β) : Spec A Unit (List β) Unit where
  en a _ := (P.next? a).isSome
  out a _ := rec a
  δ a _ _ := (P.next? a).getD a

section Unit

variable {I S O : Type} {M : Model I S O}

/-- One cycle of a pipeline against the architecture: a retiring token is one step and shows its
record; a cycle with no retiring token keeps the state and shows nothing. -/
def ArchOK (P : Isa A) (rec : A → List β) (α : S → A) (retires : I → S → Bool)
    (shows : I → S → List β) (x : I) (s s' : S) : Prop :=
  if retires x s then P.next? (α s) = some (α s') ∧ shows x s = rec (α s)
  else α s' = α s ∧ shows x s = []

/-- The spec's events of a cycle: one step per retiring token. -/
def archEvs (retires : I → S → Bool) (x : I) (s : S) : List (Ev Unit Unit) :=
  if retires x s then [((), ())] else []

/-- **The pipeline refines the architecture** up to stuttering, over the window of a run whose
cycles meet `ArchOK`. -/
theorem arch_refines (P : Isa A) (rec : A → List β) (α : S → A) (retires : I → S → Bool)
    (shows : I → S → List β) {i : Nat → I} {s : S} {R n : Nat}
    (h : ∀ k, R ≤ k → k < n →
      ArchOK P rec α retires shows (i k) (M.after i s k) (M.after i s (k + 1))) :
    (M.window α (archEvs retires) i s R n).Refines (isaSpec P rec) := by
  apply Model.window_refines
  intro k hk hkn
  have hk' := h k hk hkn
  unfold ArchOK at hk'
  unfold archEvs
  split at hk'
  · rename_i hr
    simp only [hr, if_true]
    refine ⟨⟨by simp [isaSpec, hk'.1], trivial⟩, ?_⟩
    simp [Spec.run, isaSpec, hk'.1]
  · rename_i hr
    simp only [hr, Bool.false_eq_true, if_false]
    exact ⟨trivial, hk'.1⟩

/-- The number of tokens retired in cycles `R .. n-1`. -/
def retired (M : Model I S O) (retires : I → S → Bool) (i : Nat → I) (s : S) (R n : Nat) : Nat :=
  (M.catFrom (fun x s => if retires x s then [()] else []) i s R n).length

/-- **The retired tokens are the architecture's steps.** Over cycles `R .. n-1` of a run whose
cycles meet `ArchOK`, what the retiring tokens showed, in order, is the architecture's trace over
as many steps as tokens retired, from the state at cycle `R`, and the state at cycle `n` is the
architecture's after those steps. -/
theorem arch_run (P : Isa A) (rec : A → List β) (α : S → A) (retires : I → S → Bool)
    (shows : I → S → List β) {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n)
    (h : ∀ k, R ≤ k → k < n →
      ArchOK P rec α retires shows (i k) (M.after i s k) (M.after i s (k + 1))) :
    M.catFrom shows i s R n = P.trace rec (α (M.after i s R)) (retired M retires i s R n) ∧
      α (M.after i s n) = P.state (α (M.after i s R)) (retired M retires i s R n) := by
  obtain ⟨d, rfl⟩ : ∃ d, n = R + d := ⟨n - R, by omega⟩
  induction d with
  | zero =>
    simp only [Nat.add_zero, retired, Model.catFrom_le _ i s R R (Nat.le_refl _), List.length_nil]
    exact ⟨rfl, rfl⟩
  | succ d ih =>
    have hge : R ≤ R + d := Nat.le_add_right _ _
    obtain ⟨ih1, ih2⟩ := ih hge (fun j hj hjk => h j hj (by omega))
    have hk := h (R + d) hge (by omega)
    rw [show R + (d + 1) = R + d + 1 by omega]
    have hcnt : retired M retires i s R (R + d + 1) =
        retired M retires i s R (R + d) + (if retires (i (R + d)) (M.after i s (R + d)) then 1 else 0) := by
      simp only [retired, Model.catFrom_succ _ i s hge, List.length_append]
      split <;> rfl
    rw [hcnt, Model.catFrom_succ _ i s hge]
    unfold ArchOK at hk
    split at hk
    · rename_i hr
      simp only [hr, if_true]
      rw [ih2] at hk
      obtain ⟨t1, t2⟩ := Isa.trace_succ P rec _ _ _ hk.1
      rw [t1, t2, ih1, hk.2]
      exact ⟨rfl, rfl⟩
    · rename_i hr
      simp only [hr, Bool.false_eq_true, if_false, Nat.add_zero]
      rw [hk.1, hk.2, List.append_nil]
      exact ⟨ih1, ih2⟩

end Unit

end Pyrope.Arch
