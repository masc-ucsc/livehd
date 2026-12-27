import Pyrope.Model
import HDLProof.Theory.Stutter

/-!
# A unit's run as a run of a channel spec

The token rules, the one-token-at-a-time model and an architecture are channel specs
(`HDLProof.Theory.Spec`). A unit's run is seen as a run of such a spec through a view: `α` reads
the spec's state from the unit's state (a hop's queue, the architectural state), and `E` gives the
spec events of a cycle from its input and state (an empty list is a stutter).

An exported goal speaks of a run up to cycle `n` (its `Run` takes the unchecked assumptions up to
`n` only), so the view is taken over a window: `Model.window α E i s R n` is HDLProof's `Exec` whose
cycles `R .. n-1` are the unit's, and whose every later cycle stutters in the state of cycle `n`.

- `Model.window_refines`: when every cycle of the window takes allowed events from `α` of its state
  to `α` of the next, the window refines the spec (`Exec.Refines`).
- `Model.window_valid`: then the window's events are a valid spec run from `α` of cycle `R` that
  ends in `α` of cycle `n` (HDLProof's `Exec.upTo_valid`).
- `Model.window_upTo`: the window's events up to cycle `n` are the unit's events of cycles
  `R .. n-1` (`Model.evsFrom`), so what is proved of the window is proved of the unit's run.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope

open HDLProof.Theory

namespace Model

variable {I S O St C O' Rs : Type} {M : Model I S O}

/-- The unit's spec events of cycles `R .. n-1`, in order. -/
def evsFrom (M : Model I S O) (E : I → S → List (Ev C Rs)) (i : Nat → I) (s : S) (R : Nat) :
    Nat → List (Ev C Rs)
  | 0 => []
  | n + 1 => evsFrom M E i s R n ++ (if R ≤ n then E (i n) (M.after i s n) else [])

theorem evsFrom_le (E : I → S → List (Ev C Rs)) (i : Nat → I) (s : S) (R : Nat) :
    ∀ n, n ≤ R → M.evsFrom E i s R n = []
  | 0, _ => rfl
  | n + 1, h => by
    simp only [evsFrom, evsFrom_le E i s R n (Nat.le_of_succ_le h), List.nil_append]
    simp [show ¬ R ≤ n by omega]

theorem evsFrom_succ (E : I → S → List (Ev C Rs)) (i : Nat → I) (s : S) {R n : Nat} (h : R ≤ n) :
    M.evsFrom E i s R (n + 1) = M.evsFrom E i s R n ++ E (i n) (M.after i s n) := by
  simp [evsFrom, h]

/-- The unit's run up to cycle `n`, seen through `α` and `E`, as a run of a spec: cycles `R .. n-1`
take `E`'s events from `α` of their state; every later cycle stutters in `α` of cycle `n`. -/
def window (M : Model I S O) (α : S → St) (E : I → S → List (Ev C Rs)) (i : Nat → I) (s : S)
    (R n : Nat) : Exec St C Rs where
  R0 := R
  arch k := α (M.after i s (min k n))
  evs k := if k < n then E (i k) (M.after i s k) else []

/-- Every cycle of the window takes allowed events from `α` of its state to `α` of the next. -/
def WindowOK (M : Model I S O) (sp : Spec St C O' Rs) (α : S → St) (E : I → S → List (Ev C Rs))
    (i : Nat → I) (s : S) (R n : Nat) : Prop :=
  ∀ k, R ≤ k → k < n → sp.Valid (α (M.after i s k)) (E (i k) (M.after i s k)) ∧
    α (M.after i s (k + 1)) = sp.run (α (M.after i s k)) (E (i k) (M.after i s k))

/-- **The window refines the spec** when each of its cycles does. -/
theorem window_refines {sp : Spec St C O' Rs} {α : S → St} {E : I → S → List (Ev C Rs)}
    {i : Nat → I} {s : S} {R n : Nat} (h : M.WindowOK sp α E i s R n) :
    (M.window α E i s R n).Refines sp := by
  intro k hk
  simp only [window]
  by_cases hkn : k < n
  · simp only [hkn, ↓reduceIte, Nat.min_eq_left (Nat.le_of_lt hkn),
      Nat.min_eq_left (show k + 1 ≤ n by omega)]
    exact h k hk hkn
  · simp only [hkn, ↓reduceIte, Nat.min_eq_right (show n ≤ k by omega),
      Nat.min_eq_right (show n ≤ k + 1 by omega)]
    exact ⟨trivial, rfl⟩

/-- The window's events up to cycle `n` are the unit's events of cycles `R .. n-1`. -/
theorem window_upTo (α : S → St) (E : I → S → List (Ev C Rs)) (i : Nat → I) (s : S) (R n : Nat) :
    ∀ k, k ≤ n → (M.window α E i s R n).upTo k = M.evsFrom E i s R k
  | 0, _ => rfl
  | k + 1, h => by
    simp only [Exec.upTo, evsFrom, window_upTo α E i s R n k (by omega)]
    simp [window, show k < n by omega]

/-- **The unit's events of cycles `R .. n-1` are a valid spec run** from `α` of cycle `R`, ending in
`α` of cycle `n`, when each cycle of the window takes allowed events (HDLProof's `upTo_valid`). -/
theorem window_valid {sp : Spec St C O' Rs} {α : S → St} {E : I → S → List (Ev C Rs)}
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h : M.WindowOK sp α E i s R n) :
    sp.Valid (α (M.after i s R)) (M.evsFrom E i s R n) ∧
      sp.run (α (M.after i s R)) (M.evsFrom E i s R n) = α (M.after i s n) := by
  have hv := Exec.upTo_valid (window_refines h) (n - R)
  rw [show (M.window α E i s R n).R0 + (n - R) = n from by simp only [window]; omega,
    window_upTo α E i s R n n (Nat.le_refl _)] at hv
  simpa [window, Nat.min_eq_left hn, Nat.min_self] using hv

/-- The unit's per-cycle lists of cycles `R .. n-1`, concatenated (for any per-cycle list). -/
def catFrom {β : Type} (M : Model I S O) (f : I → S → List β) (i : Nat → I) (s : S) (R : Nat) :
    Nat → List β
  | 0 => []
  | n + 1 => catFrom M f i s R n ++ (if R ≤ n then f (i n) (M.after i s n) else [])

theorem catFrom_le {β : Type} (f : I → S → List β) (i : Nat → I) (s : S) (R : Nat) :
    ∀ n, n ≤ R → M.catFrom f i s R n = []
  | 0, _ => rfl
  | n + 1, h => by
    simp only [catFrom, catFrom_le f i s R n (Nat.le_of_succ_le h), List.nil_append]
    simp [show ¬ R ≤ n by omega]

theorem catFrom_succ {β : Type} (f : I → S → List β) (i : Nat → I) (s : S) {R n : Nat} (h : R ≤ n) :
    M.catFrom f i s R (n + 1) = M.catFrom f i s R n ++ f (i n) (M.after i s n) := by
  simp [catFrom, h]

/-- **What a window presents, cycle by cycle.** When each cycle of the window takes allowed events
from `α` of its state to `α` of the next, the window's events annotated with what they present
(`Spec.annot`) are the cycles' own annotated events, concatenated. -/
theorem annot_window {sp : Spec St C O' Rs} {α : S → St} {E : I → S → List (Ev C Rs)}
    {i : Nat → I} {s : S} {R n : Nat} (h : M.WindowOK sp α E i s R n) :
    ∀ k, R ≤ k → k ≤ n →
      sp.annot (α (M.after i s R)) (M.evsFrom E i s R k) =
        M.catFrom (fun x s => sp.annot (α s) (E x s)) i s R k := by
  intro k hk hkn
  induction k with
  | zero =>
    rw [evsFrom_le E i s R 0 (Nat.zero_le _)]
    simp [catFrom, Spec.annot]
  | succ k ih =>
    rcases Nat.lt_or_ge k R with hlt | hge
    · rw [evsFrom_le E i s R (k + 1) (by omega)]
      have : M.catFrom (fun x s => sp.annot (α s) (E x s)) i s R (k + 1) = [] := by
        clear ih h hk hkn
        induction k with
        | zero => simp [catFrom, show ¬ R ≤ 0 by omega]
        | succ k ih2 =>
          simp only [catFrom] at ih2 ⊢
          rw [ih2 (by omega)]
          simp [show ¬ R ≤ k + 1 by omega]
      rw [this]; rfl
    · have hw : R ≤ k := hge
      rw [evsFrom_succ E i s hw, Spec.annot_append, ih hw (by omega)]
      have hv := window_valid hw (fun j hj hjk => h j hj (by omega))
      rw [hv.2]
      simp [catFrom, hw]

/-- A function on lists that keeps concatenation goes through `catFrom`. -/
theorem map_catFrom {β γ : Type} (F : List β → List γ) (hnil : F [] = [])
    (happ : ∀ a b, F (a ++ b) = F a ++ F b) (f : I → S → List β) (i : Nat → I) (s : S) (R : Nat) :
    ∀ n, F (M.catFrom f i s R n) = M.catFrom (fun x s => F (f x s)) i s R n
  | 0 => hnil
  | n + 1 => by
    simp only [catFrom, happ, map_catFrom F hnil happ f i s R n]
    split <;> simp [hnil]

/-- `catFrom` reads only the cycles of the window. -/
theorem catFrom_congr {β : Type} (f g : I → S → List β) (i : Nat → I) (s : S) (R : Nat) :
    ∀ n, (∀ k, R ≤ k → k < n → f (i k) (M.after i s k) = g (i k) (M.after i s k)) →
      M.catFrom f i s R n = M.catFrom g i s R n
  | 0, _ => rfl
  | n + 1, h => by
    simp only [catFrom]
    rw [catFrom_congr f g i s R n (fun k hk hkn => h k hk (by omega))]
    split
    · rw [h n (by assumption) (Nat.lt_succ_self n)]
    · rfl

end Model

end Pyrope
