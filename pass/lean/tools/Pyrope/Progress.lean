import Pyrope.Window
import HDLProof.Theory.Progress

/-!
# Progress from a decreasing measure

A refinement says only that what a unit does is allowed: a unit that never retires refines every
architecture. Pyrope reserves `progress[op](within=N)` for the claim that a token waiting at a
point is over within `N` cycles; until it exists, the claim is a Lean theorem with a decreasing
measure. This file gives that theorem, built on HDLProof's ranks (`HDLProof.Theory.Progress`).

A unit's wait: `waiting s` says a token waits (at a point, or between two points) in state `s`, and
`fires x s` that the awaited event happens in the cycle (the token is over). A waiting token keeps
waiting until it fires (`Keeps`).
- `waitSpec`: a wait as a channel spec, with channels `start` and `done`; `waitExec`: a unit's run
  as a run of it (`waitExec_refines`).
- **`within`**: a measure `μ` of the state that falls on every cycle a token waits and does not fire.
  A token waiting at cycle `n` fires within `μ` (state at `n`) cycles. From HDLProof's
  `helpful_bound`, every cycle helpful.
- **`eventually`**: the measure may stay while the wait depends on the environment. `sel s` names
  the environment requirement the wait depends on (`none`: the unit's own work); a cycle is helpful
  when it is the unit's own work or the requirement is met. The measure never rises on a waiting
  cycle, falls on a helpful one, and when it stays the wait depends on the same requirement and the
  requirement is enabled. Under justice (a requirement enabled from some cycle on is eventually met),
  a waiting token eventually fires. From HDLProof's `channel_progress_p`.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Progress

open HDLProof.Theory

/-- The channels of a wait. -/
inductive WCh where
  | start
  | done
  deriving DecidableEq, Repr

/-- **A wait**: `done` (the awaited event) is allowed while waiting, `start` while not. -/
def waitSpec : Spec Bool WCh Unit Unit where
  en b c := match c with
    | .start => !b
    | .done => b
  out _ _ := ()
  δ _ c _ := match c with
    | .start => true
    | .done => false

variable {I S O : Type} {M : Model I S O}

/-- A unit's waits from cycle `R` on, as a run of `waitSpec`: the awaited event when it happens to
a waiting token, then a new wait when one starts. -/
def waitExec (M : Model I S O) (waiting : S → Bool) (fires : I → S → Bool) (i : Nat → I) (s : S)
    (R : Nat) : Exec Bool WCh Unit where
  R0 := R
  arch n := waiting (M.after i s n)
  evs n :=
    (if waiting (M.after i s n) && fires (i n) (M.after i s n) then [(.done, ())] else []) ++
    (if waiting (M.after i s (n + 1)) && !(waiting (M.after i s n) && !fires (i n) (M.after i s n))
      then [(.start, ())] else [])

/-- A waiting token keeps waiting until it fires, on every cycle from `R` on. -/
def Keeps (M : Model I S O) (waiting : S → Bool) (fires : I → S → Bool) (i : Nat → I) (s : S)
    (R : Nat) : Prop :=
  ∀ n, R ≤ n → waiting (M.after i s n) = true → fires (i n) (M.after i s n) = false →
    waiting (M.after i s (n + 1)) = true

theorem waitExec_refines {waiting : S → Bool} {fires : I → S → Bool} {i : Nat → I} {s : S} {R : Nat}
    (hk : Keeps M waiting fires i s R) : (waitExec M waiting fires i s R).Refines waitSpec := by
  intro n hn
  simp only [waitExec]
  have hkn := hk n hn
  cases hw : waiting (M.after i s n) <;> cases hf : fires (i n) (M.after i s n) <;>
    cases hw' : waiting (M.after i s (n + 1)) <;>
    simp_all [Spec.Valid, Spec.run, waitSpec]

/-- The awaited event in cycle `n` of `waitExec` is a waiting token that fires. -/
theorem done_mem {waiting : S → Bool} {fires : I → S → Bool} {i : Nat → I} {s : S} {R n : Nat}
    (h : ∃ e ∈ (waitExec M waiting fires i s R).evs n, e.1 = WCh.done) :
    waiting (M.after i s n) = true ∧ fires (i n) (M.after i s n) = true := by
  obtain ⟨e, he, hc⟩ := h
  simp only [waitExec, List.mem_append] at he
  rcases he with he | he
  · split at he
    · rename_i hwf; simp only [Bool.and_eq_true] at hwf; exact hwf
    · simp at he
  · split at he
    · simp only [List.mem_singleton] at he; rw [he] at hc; cases hc
    · simp at he

/-- No awaited event in a cycle where the token does not fire. -/
theorem free_done {waiting : S → Bool} {fires : I → S → Bool} {i : Nat → I} {s : S} {R n : Nat}
    (hf : fires (i n) (M.after i s n) = false) :
    Spec.Free WCh.done ((waitExec M waiting fires i s R).evs n) := by
  intro e he hc
  have := done_mem (M := M) ⟨e, he, hc⟩
  rw [hf] at this
  cases this.2

/-- Every cycle helpful: the count of helpful cycles is the window's length. -/
theorem helpfulCount_all {J : Type} (G : HDLProof.Theory.Progress WCh J) (c : WCh) (n : Nat)
    (h : ∀ m, G.helpful m c = true) : ∀ L, G.helpfulCount c n L = L
  | 0 => rfl
  | L + 1 => by simp [HDLProof.Theory.Progress.helpfulCount, helpfulCount_all G c n h L, h]

/-- **A token waiting at cycle `n` fires within `μ` cycles.** On every cycle from `R` on where a
token waits and does not fire, it keeps waiting and the measure `μ` falls. -/
theorem within (waiting : S → Bool) (fires : I → S → Bool) (μ : S → Nat) {i : Nat → I} {s : S}
    {R : Nat} (hk : Keeps M waiting fires i s R)
    (hdec : ∀ n, R ≤ n → waiting (M.after i s n) = true → fires (i n) (M.after i s n) = false →
      μ (M.after i s (n + 1)) < μ (M.after i s n)) :
    ∀ n, R ≤ n → waiting (M.after i s n) = true →
      ∃ j, j ≤ μ (M.after i s n) ∧ fires (i (n + j)) (M.after i s (n + j)) = true := by
  intro n hn hw
  let X := waitExec M waiting fires i s R
  let G : HDLProof.Theory.Progress WCh Empty :=
    { rank := fun m _ => μ (M.after i s m), sel := fun _ _ => none,
      reqEn := fun _ e => e.elim, fires := fun _ e => e.elim }
  have hS : G.SoundAt waitSpec X .done := by
    intro m hm hen hfree
    have hwm : waiting (M.after i s m) = true := hen
    have hfm : fires (i m) (M.after i s m) = false := by
      cases hf : fires (i m) (M.after i s m)
      · rfl
      · exact absurd (List.mem_append_left _ (by simp [X, waitExec, hwm, hf])) (fun h =>
          hfree (.done, ()) h rfl)
    have := hdec m hm hwm hfm
    refine ⟨Nat.le_of_lt this, fun _ => this, fun h => ?_⟩
    simp only [G] at h; omega
  apply Classical.byContradiction
  intro hno
  have hnf : ∀ j, j ≤ μ (M.after i s n) → fires (i (n + j)) (M.after i s (n + j)) = false := by
    intro j hj
    cases hf : fires (i (n + j)) (M.after i s (n + j))
    · rfl
    · exact absurd ⟨j, hj, hf⟩ hno
  have hwait : ∀ j, j ≤ μ (M.after i s n) + 1 → waiting (M.after i s (n + j)) = true := by
    intro j hj
    induction j with
    | zero => simpa using hw
    | succ j ih =>
      rw [show n + (j + 1) = n + j + 1 by omega]
      exact hk (n + j) (by omega) (ih (by omega)) (hnf j (by omega))
  have hb := helpful_bound hS n hn (μ (M.after i s n) + 1) (fun j hj =>
    ⟨hwait j (by omega), free_done (hnf j (by omega))⟩)
  rw [helpfulCount_all G .done n (fun _ => rfl)] at hb
  have hb' : μ (M.after i s n) + 1 + μ (M.after i s (n + (μ (M.after i s n) + 1))) ≤
      μ (M.after i s n) := hb
  omega

/-- **Under justice, a waiting token fires.** The measure `μ` never rises on a cycle where a token
waits and does not fire, falls when the cycle is helpful (the unit's own work, `sel = none`, or the
requirement `sel` names is met), and when it stays the wait depends on the same requirement and that
requirement is enabled. If the environment is just (every requirement enabled from some cycle on is
met later), a token waiting at cycle `n` fires at some cycle `m ≥ n`. -/
theorem eventually {J : Type} (waiting : S → Bool) (fires : I → S → Bool) (μ : S → Nat)
    (sel : S → Option J) (reqEn met : J → I → S → Bool) {i : Nat → I} {s : S} {R : Nat}
    (hk : Keeps M waiting fires i s R)
    (hrank : ∀ n, R ≤ n → waiting (M.after i s n) = true → fires (i n) (M.after i s n) = false →
      μ (M.after i s (n + 1)) ≤ μ (M.after i s n) ∧
      ((match sel (M.after i s n) with
        | none => true
        | some j => met j (i n) (M.after i s n)) = true →
        μ (M.after i s (n + 1)) < μ (M.after i s n)) ∧
      (μ (M.after i s (n + 1)) = μ (M.after i s n) →
        sel (M.after i s (n + 1)) = sel (M.after i s n) ∧
        ∀ j, sel (M.after i s n) = some j → reqEn j (i n) (M.after i s n) = true))
    (hjust : ∀ j n, (∀ m, n ≤ m → reqEn j (i m) (M.after i s m) = true) →
      ∃ m, n ≤ m ∧ met j (i m) (M.after i s m) = true) :
    ∀ n, R ≤ n → waiting (M.after i s n) = true →
      ∃ m, n ≤ m ∧ fires (i m) (M.after i s m) = true := by
  intro n hn hw
  let X := waitExec M waiting fires i s R
  let G : HDLProof.Theory.Progress WCh J :=
    { rank := fun m _ => μ (M.after i s m), sel := fun m _ => sel (M.after i s m),
      reqEn := fun m j => reqEn j (i m) (M.after i s m), fires := fun m j => met j (i m) (M.after i s m) }
  have hS : G.SoundAt waitSpec X .done := by
    intro m hm hen hfree
    have hwm : waiting (M.after i s m) = true := hen
    have hfm : fires (i m) (M.after i s m) = false := by
      cases hf : fires (i m) (M.after i s m)
      · rfl
      · exact absurd (List.mem_append_left _ (by simp [X, waitExec, hwm, hf])) (fun h =>
          hfree (.done, ()) h rfl)
    obtain ⟨h1, h2, h3⟩ := hrank m hm hwm hfm
    refine ⟨h1, fun hh => h2 ?_, fun he => h3 he⟩
    simp only [HDLProof.Theory.Progress.helpful, G] at hh
    exact hh
  have hJ : G.Just := fun j n h => hjust j n h
  obtain ⟨m, hm, hev⟩ := channel_progress_p (P := fun _ => True) (fun _ _ _ _ _ => trivial)
    (fun b c d _ _ hcd hc hd => by
      cases c <;> cases d <;> simp_all [waitSpec])
    (waitExec_refines hk) trivial hS hJ n hn hw
  exact ⟨m, hm, (done_mem hev).2⟩

end Pyrope.Progress
