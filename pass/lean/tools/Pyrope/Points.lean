import Pyrope.Token
import Pyrope.Progress

/-!
# What the fields of a point mean: `kill`, `when`, `stable`, `beats`

The goals mode reads a point's fields into its ghost model (inou/prp/prp2lnast_goals.cpp). Each
section here states one field as the goals write it, and proves what it gives for every run.

- **`kill`** (a token's `kill=`): a token is dropped wherever it is. In an `order` hop that keeps
  its tokens, the queue keeps the tokens that are not killed, in order, and the oldest leaves when
  it is over (`killNext`). `kill_cycle`: what moves on in a cycle followed by the queue after it
  is a sublist of the queue before followed by what enters. `kill_run`: over a run, what moved on
  followed by the queue is a sublist of what entered (in order, none twice; the killed ones gone).
- **`when`** (a point's `when=`): a token that leaves the previous point enters the hop only when
  the condition holds. `when_sublist`: the tokens that enter are a sublist of those that left the
  previous point; `when_run`: with `Token.order_run` on the hop, what moves on from it too.
- **`stable`** (`stable=true`, and every fluid port): a token presented and not taken keeps its
  values. `StableOK` is the goal `token.<t>.stable.<p>` with its ghost (`held`, `was`);
  `stable_run`: a token presented at cycle `k` and not taken until cycle `m` shows the same values
  at every cycle from `k` to `m`.
- **`beats`** (`beats=N`): a token is one burst of `N` beats; it moves on with its first beat and is
  over with its last. `beatNext` is the ghost counter `left`; `beats_run`: from the cycle a burst
  starts, the beats left plus the beats taken are `N`, so the token is over exactly at its `N`-th
  taken beat; `beats_consecutive`: while a burst is under way no other token moves on, so a token's
  beats are consecutive.

Program order (`program_order`, an `order` hop after a `tag` hop) is `Tracker.in_order`; a fluid port
as a point is a point whose `valid`, `retry` and data are the port's, with `stable` (the theorems of
the rules apply to it as to any point).

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Points

open HDLProof.Theory Pyrope.Token

variable {D : Type}

/-! ## `kill` -/

/-- The queue of an `order` hop whose tokens may be killed anywhere (the goals mode's `keep_alive`):
the oldest stays unless it is over or killed, every other token stays unless it is killed, then an
entering token joins the end unless it passes through an empty queue. -/
def killNext (kill : D → Bool) (q : List D) (c : Cycle D) : List D :=
  (match q with
    | [] => []
    | a :: t => (if c.gone || kill a then [] else [a]) ++ t.filter (fun d => !kill d)) ++
  (match c.enter with
    | some d => if c.gone = true ∧ q = [] then [] else [d]
    | none => [])

/-- **One cycle with kills**: what moves on, followed by the queue after the cycle, is a sublist of
the queue before followed by what enters. -/
theorem kill_cycle (kill : D → Bool) (q : List D) (c : Cycle D) :
    List.Sublist ((leaving q c).toList ++ killNext kill q c) (q ++ c.enter.toList) := by
  unfold killNext leaving overValues
  cases q with
  | nil =>
    cases he : c.enter <;> cases hg : c.gone <;> cases hd : c.drop <;> simp
  | cons a t =>
    have hf : List.Sublist (t.filter (fun d => !kill d)) t := List.filter_sublist
    cases he : c.enter <;> cases hg : c.gone <;> cases hd : c.drop <;> cases hk : kill a <;>
      simp only [he, hg, hd, hk, Bool.false_eq_true, if_false, if_true, Bool.or_false,
        Bool.or_true, Bool.false_or, Option.toList_none, Option.toList_some, List.nil_append,
        List.singleton_append, List.cons_append, List.append_nil, reduceCtorEq, false_and,
        and_false, Bool.true_eq_false]
    all_goals first
      | exact (hf.append (List.Sublist.refl _)).cons₂ a
      | exact hf.cons₂ a
      | exact (hf.append (List.Sublist.refl _)).cons a
      | exact hf.cons a

section Unit

variable {I S O : Type} {M : Model I S O}

/-- **What `kill` means for a unit.** If the hop's queue is empty at cycle `R` and follows
`killNext` on every cycle up to `n` (`kill` says which tokens the cycle kills), then over cycles `R .. n-1` the values that moved on, followed
by the queue, are a sublist of the values that entered: in order, none twice, the killed ones
gone. -/
theorem kill_run (kill : I → S → D → Bool) (α : S → List D) (ev : I → S → Cycle D) {i : Nat → I} {s : S}
    {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = killNext (kill (i k) (M.after i s k)) (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    List.Sublist
      (M.catFrom (fun x s => (leaving (α s) (ev x s)).toList) i s R n ++ α (M.after i s n))
      (M.catFrom (fun x s => (ev x s).enter.toList) i s R n) := by
  induction n with
  | zero =>
    rw [show R = 0 by omega] at h0
    simp [Model.catFrom, h0]
  | succ n ih =>
    rcases Nat.lt_or_ge n R with h | h
    · rw [show R = n + 1 by omega] at h0
      rw [Model.catFrom_le _ i s R (n + 1) (by omega), Model.catFrom_le _ i s R (n + 1) (by omega), h0]
      exact List.Sublist.slnil
    · have ih' := ih h (fun k hk hkn => hstep k hk (by omega))
      rw [Model.catFrom_succ _ i s h, Model.catFrom_succ _ i s h, hstep n h (by omega),
        List.append_assoc]
      exact (List.Sublist.append_left (kill_cycle _ _ _) _).trans
        (by rw [← List.append_assoc]; exact ih'.append (List.Sublist.refl _))

/-- What moved on from a hop with kills is a sublist of what entered it. -/
theorem kill_left_sublist (kill : I → S → D → Bool) (α : S → List D) (ev : I → S → Cycle D) {i : Nat → I}
    {s : S} {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = killNext (kill (i k) (M.after i s k)) (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    List.Sublist (M.catFrom (fun x s => (leaving (α s) (ev x s)).toList) i s R n)
      (M.catFrom (fun x s => (ev x s).enter.toList) i s R n) :=
  (List.sublist_append_left _ _).trans (kill_run kill α ev hn h0 hstep)

/-! ## `when` -/

/-- **`when`: the tokens that enter are a sublist of those that left the previous point.** The
hop's entering token is the previous point's leaving one when the condition holds. -/
theorem when_sublist (w : I → S → Bool) (left enter : I → S → Option D) {i : Nat → I} {s : S}
    {R n : Nat}
    (hlink : ∀ k, R ≤ k → k < n → enter (i k) (M.after i s k) =
      if w (i k) (M.after i s k) then left (i k) (M.after i s k) else none) :
    List.Sublist (M.catFrom (fun x s => (enter x s).toList) i s R n)
      (M.catFrom (fun x s => (left x s).toList) i s R n) := by
  induction n with
  | zero => exact List.Sublist.slnil
  | succ n ih =>
    simp only [Model.catFrom]
    have ih' := ih (fun k hk hkn => hlink k hk (by omega))
    split
    · rename_i h
      rw [hlink n h (Nat.lt_succ_self n)]
      split
      · exact ih'.append (List.Sublist.refl _)
      · simpa using ih'.trans (List.sublist_append_left _ _)
    · simpa using ih'

/-- **What a `when` hop moves on**: with `Token.order_run`'s hypotheses on the hop (capacity `cap`)
and its entering token the previous point's leaving one when the condition holds, what moves on
from the hop is a sublist of what left the previous point. -/
theorem when_run (cap : Nat) (hcap : 0 < cap) (w : I → S → Bool) (left : I → S → Option D)
    (α : S → List D) (ev : I → S → Cycle D) {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n)
    (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = fifoNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      orderOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        capOK cap (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hlink : ∀ k, R ≤ k → k < n → (ev (i k) (M.after i s k)).enter =
      if w (i k) (M.after i s k) then left (i k) (M.after i s k) else none) :
    List.Sublist (leftOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)))
      (M.catFrom (fun x s => (left x s).toList) i s R n) := by
  obtain ⟨heq, -⟩ := order_run cap hcap α ev hn h0 hstep hok
  obtain ⟨win, -⟩ := order_window cap hcap α ev h0 hstep hok
  have ann := Model.annot_window win n hn (Nat.le_refl _)
  rw [h0] at ann
  have he : enteredOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)) =
      M.catFrom (fun x s => (ev x s).enter.toList) i s R n := by
    rw [ann, Model.map_catFrom enteredOf rfl (enteredOf_append (D := D))]
    apply Model.catFrom_congr
    intro k _ _
    simp only [hopEvs, enteredOf_cycle]
  have h1 : List.Sublist (leftOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)))
      (enteredOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n))) := by
    rw [heq]; exact (left_sublist_gone _).trans (List.sublist_append_left _ _)
  rw [he] at h1
  exact h1.trans (when_sublist w left (fun x s => (ev x s).enter) hlink)

/-! ## `stable` -/

/-- `token.<t>.stable.<p>` with its ghost: `held` (last cycle a token was presented with `stable`
and not taken) and `was` (the values the point showed last cycle). -/
def StableOK (held : Bool) (was : D) (valid : Bool) (now : D) : Prop :=
  held = true → valid = true ∧ now = was

/-- **What `stable` means for a unit.** `valid`, `takes` and `val` read the point; the ghost `held`
and `was` follow the goals mode's update (`held` is "presented and not taken", `was` the values of
the cycle), and every cycle passes `token.<t>.stable.<p>`. Then a token presented at cycle `k` and
not taken at cycles `k .. m-1` is presented at cycle `m` with the same values. -/
theorem stable_run (valid takes : I → S → Bool) (val : I → S → D) (held : S → Bool) (was : S → D)
    {i : Nat → I} {s : S} {R : Nat}
    (hheld : ∀ k, R ≤ k → held (M.after i s (k + 1)) =
      (valid (i k) (M.after i s k) && !takes (i k) (M.after i s k)))
    (hwas : ∀ k, R ≤ k → was (M.after i s (k + 1)) = val (i k) (M.after i s k))
    (hok : ∀ k, R ≤ k → StableOK (held (M.after i s k)) (was (M.after i s k))
      (valid (i k) (M.after i s k)) (val (i k) (M.after i s k))) :
    ∀ k, R ≤ k → valid (i k) (M.after i s k) = true → ∀ L,
      (∀ j, j < L → takes (i (k + j)) (M.after i s (k + j)) = false) →
      valid (i (k + L)) (M.after i s (k + L)) = true ∧
        val (i (k + L)) (M.after i s (k + L)) = val (i k) (M.after i s k) := by
  intro k hk hv L hnt
  induction L with
  | zero => exact ⟨hv, rfl⟩
  | succ L ih =>
    obtain ⟨h1, h2⟩ := ih (fun j hj => hnt j (by omega))
    have hh : held (M.after i s (k + L + 1)) = true := by
      rw [hheld (k + L) (by omega), h1, hnt L (by omega)]; rfl
    obtain ⟨hv', hval⟩ := hok (k + L + 1) (by omega) hh
    rw [show k + (L + 1) = k + L + 1 by omega]
    refine ⟨hv', ?_⟩
    rw [hval, hwas (k + L) (by omega), h2]

/-! ## `beats` -/

/-- One cycle of a point with `beats`: whether the point takes a beat, and how many beats the
presented token has (its `beats` field). -/
structure BeatCycle where
  takes : Bool
  beats : Nat

/-- The beats still to come after the cycle, as the goals mode's `left`: none at the start of a
burst; the first beat taken leaves `beats - 1`, every later one one less. -/
def beatNext (left : Nat) (c : BeatCycle) : Nat :=
  if c.takes then (if left = 0 then c.beats else left) - 1 else left

/-- The token moves on with the first beat of its burst. -/
def beatLeaves (left : Nat) (c : BeatCycle) : Bool := c.takes && left == 0

/-- The token is over with the last beat of its burst. -/
def beatGone (left : Nat) (c : BeatCycle) : Bool :=
  c.takes && (if left = 0 then c.beats else left) == 1

theorem beat_start (c : BeatCycle) (N : Nat) (ht : c.takes = true) (hN : c.beats = N) (h1 : 1 ≤ N)
    (hg : beatGone 0 c = false) : beatNext 0 c + (0 + if c.takes then 1 else 0) = N ∧ 1 ≤ beatNext 0 c := by
  obtain ⟨tk, bt⟩ := c
  simp only at ht hN
  subst ht hN
  simp [beatGone] at hg
  simp only [beatNext, if_true]
  omega

theorem beat_step (l : Nat) (c : BeatCycle) (cnt N : Nat) (h : l + cnt = N) (h1 : 1 ≤ l)
    (hg : beatGone l c = false) :
    beatNext l c + (cnt + if c.takes then 1 else 0) = N ∧ 1 ≤ beatNext l c := by
  obtain ⟨tk, bt⟩ := c
  have hne : l ≠ 0 := by omega
  cases tk
  · simp only [beatNext, Bool.false_eq_true, if_false]; omega
  · simp [beatGone, hne] at hg
    simp only [beatNext, hne, if_true, if_false]
    omega

/-- **A burst of `N` beats is over at its `N`-th taken beat.** `left` follows `beatNext` from cycle
`k0`, where a burst of `N ≥ 1` beats starts (the point takes its first beat). Then while the token
is not over, the beats left plus the beats taken since `k0` are `N`, and at least one is left: the
token is over exactly at the cycle it takes its `N`-th beat. -/
theorem beats_run (left : S → Nat) (bc : I → S → BeatCycle) {i : Nat → I} {s : S} {k0 N : Nat}
    (hstep : ∀ k, k0 ≤ k → left (M.after i s (k + 1)) =
      beatNext (left (M.after i s k)) (bc (i k) (M.after i s k)))
    (hstart : beatLeaves (left (M.after i s k0)) (bc (i k0) (M.after i s k0)) = true)
    (hN : (bc (i k0) (M.after i s k0)).beats = N) (hN1 : 1 ≤ N) :
    ∀ L, 0 < L → (∀ j, j < L → beatGone (left (M.after i s (k0 + j))) (bc (i (k0 + j)) (M.after i s (k0 + j))) = false) →
      left (M.after i s (k0 + L)) +
          Progress.countFrom (fun m => (bc (i m) (M.after i s m)).takes) k0 L = N ∧
        1 ≤ left (M.after i s (k0 + L)) := by
  intro L hL hng
  have hs : (bc (i k0) (M.after i s k0)).takes = true ∧ left (M.after i s k0) = 0 := by
    simpa [beatLeaves] using hstart
  induction L with
  | zero => omega
  | succ L ih =>
    rw [show k0 + (L + 1) = k0 + L + 1 by omega, hstep (k0 + L) (by omega)]
    have hc : Progress.countFrom (fun m => (bc (i m) (M.after i s m)).takes) k0 (L + 1) =
        Progress.countFrom (fun m => (bc (i m) (M.after i s m)).takes) k0 L +
          (if (bc (i (k0 + L)) (M.after i s (k0 + L))).takes then 1 else 0) := rfl
    rw [hc]
    have hg := hng L (by omega)
    rcases Nat.eq_zero_or_pos L with hL0 | hLp
    · subst hL0
      have e : Progress.countFrom (fun m => (bc (i m) (M.after i s m)).takes) k0 0 = 0 := rfl
      rw [e]
      simp only [Nat.add_zero] at hg ⊢
      rw [hs.2] at hg ⊢
      exact beat_start _ _ hs.1 hN hN1 hg
    · obtain ⟨h1, h2⟩ := ih hLp (fun j hj => hng j (by omega))
      exact beat_step _ _ _ _ h1 h2 hg

/-- **The beats of a token are consecutive**: while a burst is under way (beats left), no token moves
on from the point. -/
theorem beats_consecutive (left : Nat) (c : BeatCycle) (h : left ≠ 0) : beatLeaves left c = false := by
  simp [beatLeaves, h]

end Unit

end Pyrope.Points
