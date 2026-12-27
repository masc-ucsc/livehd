import Pyrope.Hops

/-!
# From token-atomic claims to "the pipeline is one token at a time"

Pyrope's reference meaning of a token is one token at a time: a machine takes one token, gives its
result, and only then takes the next. A pipeline holds several tokens at once; a claim per token
(`ensures[t](...)`, each operand read at its home point for the same token) speaks of one token
only. This file turns such claims into the reference meaning.

- `oneAtATime step`: the reference as a channel spec (`HDLProof.Theory.Spec`). Its state is the
  architectural state `A` and the token it holds; `take` takes a token's values `d`, `give` gives
  `(step a d).2` and moves to `(step a d).1`. `step` is any function: a pure function of the token
  (`A = Unit`), or one that reads and writes state (a register file).
- `AtomicOK step α retire`: the token-atomic claim of one cycle. `retire x s` is the token that is
  over at the last point in this cycle (its values `d` as they were when it entered, and its result
  `e`), and `α s` the architectural state as the tokens that retired left it. A retiring token's
  result is `step`'s on the state before it, and the state after it is `step`'s; a cycle with no
  retiring token keeps the state.
- `atomic_refines`: when every cycle from reset to `n` meets the claim, the unit refines the
  reference up to stuttering (HDLProof's `Exec.Refines`): each retiring cycle is one `take` and one
  `give`, every other cycle a stutter.
- `atomic_run`: the results the unit retired over cycles `R .. n-1` are the reference's on the
  values of the tokens it retired, in that order (`seqOut`), and the state is the reference's
  (`seqState`).
- `pipe_run`: with `order_run` (or `stage_run`) for the hop that leads to the last point, the
  values the unit retired are a sublist of those it accepted, and a prefix when no token is
  dropped: the pipeline gives what one token at a time gives on the tokens it accepted.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Atomic

open HDLProof.Theory Pyrope.Token

/-- The channels of the one-token-at-a-time machine. -/
inductive Ch where
  | take
  | give
  deriving DecidableEq, Repr

variable {A D E : Type}

/-- **One token at a time**: take a token, give its result, then take the next. -/
def oneAtATime (step : A → D → A × E) : Spec (A × Option D) Ch (Option E) (Option D) where
  en s c := match c with
    | .take => s.2.isNone
    | .give => s.2.isSome
  out s c := match c with
    | .take => none
    | .give => s.2.map fun d => (step s.1 d).2
  δ s c r := match c with
    | .take => (s.1, r)
    | .give => match s.2 with
      | some d => ((step s.1 d).1, none)
      | none => s

/-- The results of the tokens `ds`, one at a time from `a`. -/
def seqOut (step : A → D → A × E) : A → List D → List E
  | _, [] => []
  | a, d :: ds => (step a d).2 :: seqOut step (step a d).1 ds

/-- The state after the tokens `ds`, one at a time from `a`. -/
def seqState (step : A → D → A × E) : A → List D → A
  | a, [] => a
  | a, d :: ds => seqState step (step a d).1 ds

theorem seqOut_append (step : A → D → A × E) :
    ∀ (a : A) (ds ds' : List D),
      seqOut step a (ds ++ ds') = seqOut step a ds ++ seqOut step (seqState step a ds) ds'
  | _, [], _ => rfl
  | a, d :: ds, ds' => by simp [seqOut, seqState, seqOut_append step _ ds ds']

theorem seqState_append (step : A → D → A × E) :
    ∀ (a : A) (ds ds' : List D), seqState step a (ds ++ ds') = seqState step (seqState step a ds) ds'
  | _, [], _ => rfl
  | a, d :: ds, ds' => by simp [seqState, seqState_append step _ ds ds']

section Unit

variable {I S O : Type} {M : Model I S O}

/-- The claim of one cycle: the retiring token's result is `step`'s on the state before it, and the
state after it is `step`'s; with no retiring token the state stays. -/
def AtomicOK (step : A → D → A × E) (α : S → A) (retire : I → S → Option (D × E)) (x : I) (s s' : S) :
    Prop :=
  match retire x s with
  | some (d, e) => e = (step (α s) d).2 ∧ α s' = (step (α s) d).1
  | none => α s' = α s

/-- The reference's events of a cycle: a retiring token is one `take` and one `give`. -/
def atomicEvs (retire : I → S → Option (D × E)) (x : I) (s : S) : List (Ev Ch (Option D)) :=
  match retire x s with
  | some (d, _) => [(.take, some d), (.give, none)]
  | none => []

/-- **The unit refines the one-token-at-a-time machine** up to stuttering, over the window of a run
whose cycles meet the claim. -/
theorem atomic_refines (step : A → D → A × E) (α : S → A) (retire : I → S → Option (D × E))
    {i : Nat → I} {s : S} {R n : Nat}
    (h : ∀ k, R ≤ k → k < n → AtomicOK step α retire (i k) (M.after i s k) (M.after i s (k + 1))) :
    (M.window (fun s => (α s, (none : Option D))) (atomicEvs retire) i s R n).Refines
      (oneAtATime step) := by
  apply Model.window_refines
  intro k hk hkn
  have hk' := h k hk hkn
  unfold AtomicOK at hk'
  unfold atomicEvs
  revert hk'
  cases retire (i k) (M.after i s k) with
  | none => intro hk'; simp only; rw [hk']; exact ⟨trivial, rfl⟩
  | some p =>
    obtain ⟨d, e⟩ := p
    intro ⟨_, hs⟩
    refine ⟨⟨rfl, rfl, trivial⟩, ?_⟩
    simp only [Spec.run, oneAtATime, hs]

/-- **The unit retires what one token at a time gives.** Over cycles `R .. n-1` of a run whose
cycles meet the claim, the results the unit retired are `seqOut step` of the values of the tokens it
retired, in order, from the state at cycle `R`; the state at cycle `n` is `seqState`'s. -/
theorem atomic_run (step : A → D → A × E) (α : S → A) (retire : I → S → Option (D × E))
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n)
    (h : ∀ k, R ≤ k → k < n → AtomicOK step α retire (i k) (M.after i s k) (M.after i s (k + 1))) :
    M.catFrom (fun x s => (retire x s).toList.map Prod.snd) i s R n =
        seqOut step (α (M.after i s R)) (M.catFrom (fun x s => (retire x s).toList.map Prod.fst) i s R n) ∧
      α (M.after i s n) =
        seqState step (α (M.after i s R)) (M.catFrom (fun x s => (retire x s).toList.map Prod.fst) i s R n) := by
  obtain ⟨d, rfl⟩ : ∃ d, n = R + d := ⟨n - R, by omega⟩
  induction d with
  | zero =>
    simp only [Nat.add_zero, Model.catFrom_le _ i s R R (Nat.le_refl _)]
    exact ⟨rfl, rfl⟩
  | succ d ih =>
    have hge : R ≤ R + d := Nat.le_add_right _ _
    obtain ⟨ih1, ih2⟩ := ih hge (fun j hj hjk => h j hj (by omega))
    have hk := h (R + d) hge (by omega)
    rw [show R + (d + 1) = R + d + 1 by omega, Model.catFrom_succ _ i s hge,
      Model.catFrom_succ _ i s hge, seqOut_append, seqState_append, ← ih1, ← ih2]
    unfold AtomicOK at hk
    revert hk
    cases retire (i (R + d)) (M.after i s (R + d)) with
    | none => intro hk; simp [seqOut, seqState, hk]
    | some p =>
      obtain ⟨d', e⟩ := p
      intro ⟨he, hs⟩
      simp [seqOut, seqState, he, hs]

/-- The values of the tokens retired, cycle by cycle, are those that moved on from the last point. -/
theorem retired_left (cap : Nat) (hcap : 0 < cap) (αq : S → List D) (ev : I → S → Cycle D)
    (res : I → S → E) {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : αq (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      αq (M.after i s (k + 1)) = fifoNext (αq (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      orderOK (αq (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        capOK cap (αq (M.after i s k)) (ev (i k) (M.after i s k))) :
    M.catFrom (fun x s => ((leaving (αq s) (ev x s)).map fun d => (d, res x s)).toList.map Prod.fst)
        i s R n = leftOf ((fifo D cap).annot [] (M.evsFrom (hopEvs αq ev) i s R n)) := by
  obtain ⟨win, -⟩ := order_window cap hcap αq ev h0 hstep hok
  have ann := Model.annot_window win n hn (Nat.le_refl _)
  rw [h0] at ann
  rw [ann, Model.map_catFrom leftOf rfl (leftOf_append (D := D))]
  apply Model.catFrom_congr
  intro k _ _
  simp only [hopEvs, leftOf_cycle]
  cases leaving (αq (M.after i s k)) (ev (i k) (M.after i s k)) <;> rfl

/-- **A pipeline is one token at a time.** The hop that leads to the last point meets `order_run`'s
hypotheses (capacity `cap`; `stage_run` gives them for `stage`), the token that retires in a cycle
is the one that moves on from the last point, with the result `res` the unit presents, and every
cycle meets the token-atomic claim. Then over cycles `R .. n-1`: the results retired are the
one-token-at-a-time machine's on the values retired (`atomic_run`); the values retired are a
sublist of the values accepted, and a prefix when no token is dropped at the last point. -/
theorem pipe_run (cap : Nat) (hcap : 0 < cap) (αq : S → List D) (ev : I → S → Cycle D)
    (step : A → D → A × E) (α : S → A) (res : I → S → E) {i : Nat → I} {s : S} {R n : Nat}
    (hn : R ≤ n) (h0 : αq (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      αq (M.after i s (k + 1)) = fifoNext (αq (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      orderOK (αq (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        capOK cap (αq (M.after i s k)) (ev (i k) (M.after i s k)))
    (hclaim : ∀ k, R ≤ k → k < n →
      AtomicOK step α (fun x s => (leaving (αq s) (ev x s)).map fun d => (d, res x s))
        (i k) (M.after i s k) (M.after i s (k + 1))) :
    let retire := fun x s => (leaving (αq s) (ev x s)).map fun d => (d, res x s)
    let ins := M.catFrom (fun x s => (retire x s).toList.map Prod.fst) i s R n
    let acc := enteredOf ((fifo D cap).annot [] (M.evsFrom (hopEvs αq ev) i s R n))
    M.catFrom (fun x s => (retire x s).toList.map Prod.snd) i s R n =
        seqOut step (α (M.after i s R)) ins ∧
      List.Sublist ins acc ∧
      ((∀ k, R ≤ k → k < n → (ev (i k) (M.after i s k)).drop = false) → ins <+: acc) := by
  intro retire ins acc
  have hrun := atomic_run step α retire hn hclaim
  have hins : ins = leftOf ((fifo D cap).annot [] (M.evsFrom (hopEvs αq ev) i s R n)) :=
    retired_left cap hcap αq ev res hn h0 hstep hok
  obtain ⟨heq, -⟩ := order_run cap hcap αq ev hn h0 hstep hok
  refine ⟨hrun.1, ?_, ?_⟩
  · rw [hins]
    show List.Sublist _ (enteredOf _)
    rw [heq]
    exact (left_sublist_gone _).trans (List.sublist_append_left _ _)
  · intro hnodrop
    have hgl := gone_left cap hcap αq ev hn h0 hstep hok hnodrop
    rw [hins, ← hgl]
    show _ <+: enteredOf _
    rw [heq]
    exact List.prefix_append _ _

end Unit

end Pyrope.Atomic
