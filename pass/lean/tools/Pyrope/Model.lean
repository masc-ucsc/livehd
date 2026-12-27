/-!
# The shape of an exported unit and its goals

`lhd formal verify --emit-dir lean:DIR` writes two files for a unit `U`:
- `U_Lgraph.lean` (from `pass.lean`): the records `U_in`, `U_state`, `U_out`, and one cycle of the
  unit, `U_next : U_in → U_state → U_state` and `U_comb : U_in → U_state → U_out`;
- `U_Goals.lean`: in namespace `Goals.Model`, `after i s n` (the state at the start of cycle `n` of
  the run from `s` on the inputs `i`), `out i s n` (the outputs of cycle `n`) and `Run i s n` (what a
  run up to cycle `n` takes as given: the reset held for the first `R` cycles and released after,
  and each unchecked assumption from cycle `R` to cycle `n`); then one definition per goal:

      def Goals.U.<kind>.<name> : Prop :=
        ∀ i s n, R ≤ n → Run i s n → (out i s n).out_goal<k> = 1

  The start state `s` is any state: a register with no value at reset keeps whatever it had.

This file states that shape once for every unit:
- `Model I S O`: a unit's `next` and `comb`; `Model.after` and `Model.out` are the Goals file's
  `after` and `out`.
- `Model.Goal M Run R bit`: the statement of one goal, for any `Run`.
- `Model.after_unique`: a function with the two equations of `after` is `M.after`. A Goals file's
  own `after` has them by `rfl`, so `Goals.U.<kind>.<name>` is `M.Goal Goals.Model.Run R (·.out_goal<k>)`
  (`Model.goal_of_after` restates a proof of the second as the first).
- `Model.inv_after`, `Model.goal_of_inv`: a goal from an inductive invariant. The invariant holds at
  cycle `R`, every cycle after reset keeps it, and on every cycle after reset it makes the goal's
  bit 1. `Model.goal_of_reset_inv`: the same when one reset cycle establishes the invariant.
- `Model.at_reset`, `Model.inv_from_reset`: the state at the end of a reset of `R` cycles, and the
  invariant at every later cycle, for any `R`. A proof that takes `R` from the Goals file's `Run`
  (its `reset_on`, `reset_off`) keeps working when the length of the reset changes.

A proof file then reads (for a goal `g` of unit `U`, its output `out_goal0`, a reset held 2 cycles):

    def M : Pyrope.Model U_Lgraph.U_in U_Lgraph.U_state U_Lgraph.U_out := ⟨U_Lgraph.U_next, U_Lgraph.U_comb⟩
    theorem «U».«ensures».«g» : Goals.«U».«ensures».«g» :=
      M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
        (M.goal_of_reset_inv ... )

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope

/-- A unit as `lhd formal verify` exports it: one cycle's next state and outputs. -/
structure Model (I S O : Type) where
  next : I → S → S
  comb : I → S → O

namespace Model

variable {I S O : Type} (M : Model I S O)

/-- The state at the start of cycle `n` of the run from `s` on the inputs `i` (the Goals file's
`after`). -/
def after (i : Nat → I) (s : S) : Nat → S
  | 0 => s
  | n + 1 => M.next (i n) (after i s n)

/-- The outputs of cycle `n` (the Goals file's `out`). -/
def out (i : Nat → I) (s : S) (n : Nat) : O :=
  M.comb (i n) (M.after i s n)

/-- One exported goal: from cycle `R` on, the goal's bit of the outputs is 1 on every run that
meets `Run`. -/
def Goal (Run : (Nat → I) → S → Nat → Prop) (R : Nat) (bit : O → BitVec 1) : Prop :=
  ∀ i s n, R ≤ n → Run i s n → bit (M.out i s n) = 1

variable {M}

/-- A function with the two equations of `after` is `M.after`. -/
theorem after_unique (f : (Nat → I) → S → Nat → S) (h0 : ∀ i s, f i s 0 = s)
    (hs : ∀ i s n, f i s (n + 1) = M.next (i n) (f i s n)) : f = M.after := by
  funext i s n
  induction n with
  | zero => rw [h0]; rfl
  | succ n ih => rw [hs, ih]; rfl

/-- **A Goals file's statement from `Goal`.** For the Goals file's own `after` (any function with
the two equations of `after`), `Goal` is the statement it writes, so a proof of `Goal` closes the
goal. -/
theorem goal_of_after {Run : (Nat → I) → S → Nat → Prop} {R : Nat} {bit : O → BitVec 1}
    (f : (Nat → I) → S → Nat → S) (h0 : ∀ i s, f i s 0 = s)
    (hs : ∀ i s n, f i s (n + 1) = M.next (i n) (f i s n)) (h : M.Goal Run R bit) :
    ∀ i s n, R ≤ n → Run i s n → bit (M.comb (i n) (f i s n)) = 1 := by
  rw [after_unique f h0 hs]
  exact h

theorem after_succ (i : Nat → I) (s : S) (n : Nat) :
    M.after i s (n + 1) = M.next (i n) (M.after i s n) := rfl

/-- **The invariant holds at every cycle from `R` to `n`.** It holds at cycle `R`, and each cycle
`k` with `R ≤ k < n` keeps it when the cycle meets `A`. -/
theorem inv_after {R : Nat} (A : I → S → Prop) (Inv : S → Prop) (i : Nat → I) (s : S) (n : Nat)
    (hstart : Inv (M.after i s R)) (hA : ∀ k, R ≤ k → k < n → A (i k) (M.after i s k))
    (hstep : ∀ x s, A x s → Inv s → Inv (M.next x s)) :
    ∀ k, R ≤ k → k ≤ n → Inv (M.after i s k) := by
  intro k hk hkn
  induction k with
  | zero => rw [show R = 0 by omega] at hstart; exact hstart
  | succ k ih =>
    rcases Nat.lt_or_ge k R with h | h
    · rw [show R = k + 1 by omega] at hstart; exact hstart
    · exact hstep _ _ (hA k h (by omega)) (ih h (by omega))

/-- **A goal from an inductive invariant.** On every run that meets `Run` up to cycle `n`: the
invariant holds at cycle `R` (`hstart`), every cycle from `R` to `n` meets `A` (`hA`: the reset is
released, the unchecked assumptions hold), a cycle that meets `A` keeps the invariant (`hstep`) and
makes the goal's bit 1 (`hgoal`). -/
theorem goal_of_inv {Run : (Nat → I) → S → Nat → Prop} {R : Nat} {bit : O → BitVec 1}
    (A : I → S → Prop) (Inv : S → Prop)
    (hstart : ∀ i s n, R ≤ n → Run i s n → Inv (M.after i s R))
    (hA : ∀ i s n, Run i s n → ∀ k, R ≤ k → k ≤ n → A (i k) (M.after i s k))
    (hstep : ∀ x s, A x s → Inv s → Inv (M.next x s))
    (hgoal : ∀ x s, A x s → Inv s → bit (M.comb x s) = 1) :
    M.Goal Run R bit := by
  intro i s n hn hrun
  have hinv := inv_after A Inv i s n (hstart i s n hn hrun)
    (fun k hk hkn => hA i s n hrun k hk (Nat.le_of_lt hkn)) hstep n hn (Nat.le_refl _)
  exact hgoal _ _ (hA i s n hrun n hn (Nat.le_refl _)) hinv

/-- **A goal from an invariant that one reset cycle establishes.** `Rst x` says the reset is held
in input `x`; the reset is held on every cycle before `R` (`hrst`, with `0 < R`), and any state
after one reset cycle meets the invariant (`hinit`). The rest is `goal_of_inv`. -/
theorem goal_of_reset_inv {Run : (Nat → I) → S → Nat → Prop} {R : Nat} {bit : O → BitVec 1}
    (Rst : I → Prop) (A : I → S → Prop) (Inv : S → Prop) (hR : 0 < R)
    (hrst : ∀ i s n, Run i s n → ∀ k, k < R → Rst (i k))
    (hA : ∀ i s n, Run i s n → ∀ k, R ≤ k → k ≤ n → A (i k) (M.after i s k))
    (hinit : ∀ x s, Rst x → Inv (M.next x s))
    (hstep : ∀ x s, A x s → Inv s → Inv (M.next x s))
    (hgoal : ∀ x s, A x s → Inv s → bit (M.comb x s) = 1) :
    M.Goal Run R bit := by
  refine goal_of_inv A Inv ?_ hA hstep hgoal
  intro i s n _ hrun
  obtain ⟨R', rfl⟩ : ∃ R', R = R' + 1 := ⟨R - 1, by omega⟩
  exact hinit _ _ (hrst i s n hrun R' (Nat.lt_succ_self _))

/-- The invariant at every cycle from `R` on, of a run that meets `Run` up to that cycle: the form
a theorem about a whole run (several goals at once, or a property that is not a goal bit) uses. -/
theorem inv_of_reset {Run : (Nat → I) → S → Nat → Prop} {R : Nat}
    (Rst : I → Prop) (A : I → S → Prop) (Inv : S → Prop) (hR : 0 < R)
    (hrst : ∀ i s n, Run i s n → ∀ k, k < R → Rst (i k))
    (hA : ∀ i s n, Run i s n → ∀ k, R ≤ k → k ≤ n → A (i k) (M.after i s k))
    (hinit : ∀ x s, Rst x → Inv (M.next x s))
    (hstep : ∀ x s, A x s → Inv s → Inv (M.next x s)) :
    ∀ i s n, R ≤ n → Run i s n → Inv (M.after i s n) := by
  intro i s n hn hrun
  obtain ⟨R', rfl⟩ : ∃ R', R = R' + 1 := ⟨R - 1, by omega⟩
  exact inv_after (M := M) (R := R' + 1) A Inv i s n
    (hinit (i R') (M.after i s R') (hrst i s n hrun R' (Nat.lt_succ_self _)))
    (fun k hk hkn => hA i s n hrun k hk (Nat.le_of_lt hkn)) hstep n hn (Nat.le_refl _)

/-- **A fact one reset cycle establishes holds at the end of a reset of `R` cycles** (`0 < R`): the
state at cycle `R` is the one after cycle `R - 1`, which holds the reset. -/
theorem at_reset {R : Nat} (Rst : I → Prop) (P : S → Prop) (hR : 0 < R) (i : Nat → I) (s : S)
    (hon : ∀ k, k < R → Rst (i k)) (hinit : ∀ x s, Rst x → P (M.next x s)) : P (M.after i s R) := by
  obtain ⟨R', rfl⟩ : ∃ R', R = R' + 1 := ⟨R - 1, by omega⟩
  exact hinit (i R') (M.after i s R') (hon R' (Nat.lt_succ_self _))

/-- **The invariant at every cycle after a reset of `R` cycles**, for one run given by its inputs:
the reset is held before cycle `R` (`hon`), every cycle from `R` on meets `A` (`hA`), one reset
cycle establishes the invariant and every cycle that meets `A` keeps it. The form a theorem about a
whole run uses, whatever the length of the reset its Goals file states. -/
theorem inv_from_reset {R : Nat} (Rst : I → Prop) (A : I → S → Prop) (Inv : S → Prop) (hR : 0 < R)
    (i : Nat → I) (s : S) (hon : ∀ k, k < R → Rst (i k))
    (hA : ∀ k, R ≤ k → A (i k) (M.after i s k))
    (hinit : ∀ x s, Rst x → Inv (M.next x s))
    (hstep : ∀ x s, A x s → Inv s → Inv (M.next x s)) :
    ∀ k, R ≤ k → Inv (M.after i s k) := fun k hk =>
  inv_after A Inv i s k (at_reset Rst Inv hR i s hon hinit) (fun j hj _ => hA j hj) hstep k hk
    (Nat.le_refl _)

end Model

end Pyrope
