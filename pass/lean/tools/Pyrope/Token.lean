import Pyrope.Window

/-!
# What each token rule means

A token goes from point to point; each hop has a rule. `lhd formal verify` keeps a ghost model of
each hop (inou/prp/prp2lnast_goals.cpp) and checks goals on it every cycle:
- `order` and `one`: a queue of at most `max` tokens (`one`: 1), oldest first; the goals
  `token.<t>.order` (a token is presented at the point only when one is in the queue or offered
  now; none is over when the queue is empty and none enters) and `token.<t>.capacity` (`one`:
  `token.<t>.one`; no token enters a full queue that none leaves);
- `stage`: an occupied bit and the token's values; the goals `token.<t>.stage.<p>` (the point
  presents a token exactly when one is there) and `token.<t>.overwritten.<p>` (no token enters
  while the one there stays);
- `tag`: one bit per tag; the goals `token.<t>.tag.<p>` (a token presented with a tag is one that
  entered with it) and `token.<t>.tag_reuse.<p>` (no token enters with a tag still in use).

Here each rule is a channel spec (`HDLProof.Theory.Spec`) with three channels per hop: a token
enters (it left the previous point; its values are the event's response), leaves (it moves on) or
is dropped (it is over at the point; a `drop` or a `kill`). The spec's state is the hop's queue.
- `fifo D cap`: `order` (`cap = max`) and `one` (`cap = 1`); `stage` is `fifo D 1` whose point
  presents a token exactly when the queue holds one.
- `tagged D T`: one slot per tag. On one tag, it is `fifo D 1` (`tag_proj`).

A cycle of a unit, as the goals mode reads it at one point, is a `Cycle` (`TagCycle` for `tag`);
`orderOK`/`capOK`, `stageOK`, `tagOK` are the goals above, and `fifoNext`, `stageNext`, `tagNext`
the ghost models' updates. The theorems:
- `fifo_cycle`, `stage_cycle`, `tag_cycle`: a cycle that passes its rule's goals is a valid spec
  run (`fifoEvs`, `tagEvs`), and the spec's state after it is the ghost model's.
- `conserve`: along any valid run of `fifo`, the values that entered are those that were over
  followed by those still inside (no token lost, none twice, in order); `gone_prefix`,
  `left_sublist`: the values that were over are a prefix of those that entered, those that moved
  on a sublist.
- `order_run`, `stage_run`, `tag_run` (**the meaning of each rule as a property of runs**): for a
  unit whose hop queue `α` follows the ghost update and passes the goals on every cycle from reset
  to `n`, the run's events up to `n` satisfy `conserve` (per tag for `tag`), and the queue holds at
  most `cap` tokens (one per tag). `stage_here`: a token that entered at cycle `k` is the one at the
  point at cycle `k + 1`.

The proofs go through HDLProof's runs of a spec (`Model.window`, `Exec.upTo_valid`). The ghost
model keeps at most `max` tokens because the solver needs a bound; the theorems here hold for any
number of cycles and any `cap`.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Token

open HDLProof.Theory

/-- The channels of one hop. -/
inductive Hop where
  | enter
  | leave
  | drop
  deriving DecidableEq, Repr

variable {D : Type}

/-- **`order` (`cap = max`) and `one` (`cap = 1`)**: a queue of at most `cap` tokens, oldest first.
An entering token's values are its event's response; a token that is over presents its values. -/
def fifo (D : Type) (cap : Nat) : Spec (List D) Hop (Option D) (Option D) where
  en q c := match c with
    | .enter => decide (q.length < cap)
    | .leave => !q.isEmpty
    | .drop => !q.isEmpty
  out q c := match c with
    | .enter => none
    | .leave => q.head?
    | .drop => q.head?
  δ q c r := match c with
    | .enter => q ++ r.toList
    | .leave => q.tail
    | .drop => q.tail

section FifoLemmas
variable {cap : Nat} {q : List D} {r : Option D}
@[simp] theorem fifo_en_enter : (fifo D cap).en q .enter = decide (q.length < cap) := rfl
@[simp] theorem fifo_en_leave : (fifo D cap).en q .leave = !q.isEmpty := rfl
@[simp] theorem fifo_en_drop : (fifo D cap).en q .drop = !q.isEmpty := rfl
@[simp] theorem fifo_out_enter : (fifo D cap).out q .enter = none := rfl
@[simp] theorem fifo_out_leave : (fifo D cap).out q .leave = q.head? := rfl
@[simp] theorem fifo_out_drop : (fifo D cap).out q .drop = q.head? := rfl
@[simp] theorem fifo_δ_enter : (fifo D cap).δ q .enter r = q ++ r.toList := rfl
@[simp] theorem fifo_δ_leave : (fifo D cap).δ q .leave r = q.tail := rfl
@[simp] theorem fifo_δ_drop : (fifo D cap).δ q .drop r = q.tail := rfl
end FifoLemmas

/-! ## What a run of a hop shows -/

/-- Of a run's events, each with what it presented (`Spec.annot`): the values of the tokens that
entered, in order. -/
def enteredOf : List (Hop × (Option D × Option D)) → List D
  | [] => []
  | (c, (_, r)) :: l => (if c = .enter then r.toList else []) ++ enteredOf l

/-- The values of the tokens that were over (left or dropped), in order. -/
def goneOf : List (Hop × (Option D × Option D)) → List D
  | [] => []
  | (c, (o, _)) :: l => (if c = .enter then [] else o.toList) ++ goneOf l

/-- The values of the tokens that left (moved on), in order. -/
def leftOf : List (Hop × (Option D × Option D)) → List D
  | [] => []
  | (c, (o, _)) :: l => (if c = .leave then o.toList else []) ++ leftOf l

/-- **Conservation**: along a valid run of `fifo` from `q`, the tokens inside at the start followed
by those that entered are those that were over followed by those inside at the end. -/
theorem conserve (cap : Nat) : ∀ (u : List (Ev Hop (Option D))) (q : List D),
    (fifo D cap).Valid q u →
    q ++ enteredOf ((fifo D cap).annot q u) =
      goneOf ((fifo D cap).annot q u) ++ (fifo D cap).run q u
  | [], q, _ => by simp [Spec.annot, enteredOf, goneOf, Spec.run]
  | (c, r) :: u, q, ⟨hen, hv⟩ => by
    have ih := conserve cap u _ hv
    cases c with
    | enter =>
      simp only [Spec.annot, enteredOf, goneOf, Spec.run, fifo_out_enter, fifo_δ_enter,
        if_true, reduceCtorEq] at ih ⊢
      simpa [List.append_assoc] using ih
    | leave =>
      cases q with
      | nil => simp at hen
      | cons a q =>
        simp only [Spec.annot, enteredOf, goneOf, Spec.run, fifo_out_leave, fifo_δ_leave,
          List.tail_cons, List.head?_cons, reduceCtorEq] at ih ⊢
        simpa using ih
    | drop =>
      cases q with
      | nil => simp at hen
      | cons a q =>
        simp only [Spec.annot, enteredOf, goneOf, Spec.run, fifo_out_drop, fifo_δ_drop,
          List.tail_cons, List.head?_cons, reduceCtorEq] at ih ⊢
        simpa using ih

/-- The values that were over are a prefix of those that entered (a run from the empty queue). -/
theorem gone_prefix (cap : Nat) (u : List (Ev Hop (Option D))) (h : (fifo D cap).Valid [] u) :
    goneOf ((fifo D cap).annot [] u) <+: enteredOf ((fifo D cap).annot [] u) := by
  have := conserve cap u [] h
  rw [List.nil_append] at this
  rw [this]
  exact List.prefix_append _ _

/-- The values that moved on are a sublist of those that were over. -/
theorem left_sublist_gone : ∀ (l : List (Hop × (Option D × Option D))), List.Sublist (leftOf l) (goneOf l)
  | [] => List.Sublist.slnil
  | (c, (o, r)) :: l => by
    have ih := left_sublist_gone l
    cases c <;> simp only [leftOf, goneOf, reduceCtorEq, if_false, if_true, List.nil_append]
    · exact ih
    · exact List.Sublist.append (List.Sublist.refl _) ih
    · exact ih.trans (List.sublist_append_right _ _)

/-- The values that moved on are a sublist of those that entered: in order, none twice. -/
theorem left_sublist (cap : Nat) (u : List (Ev Hop (Option D))) (h : (fifo D cap).Valid [] u) :
    List.Sublist (leftOf ((fifo D cap).annot [] u)) (enteredOf ((fifo D cap).annot [] u)) :=
  (left_sublist_gone _).trans (gone_prefix cap u h).sublist

/-- A valid run of `fifo` keeps at most `cap` tokens inside. -/
theorem run_length (cap : Nat) : ∀ (u : List (Ev Hop (Option D))) (q : List D),
    (fifo D cap).Valid q u → q.length ≤ cap → ((fifo D cap).run q u).length ≤ cap
  | [], _, _, h => h
  | (c, r) :: u, q, ⟨hen, hv⟩, h => by
    apply run_length cap u _ hv
    cases c with
    | enter =>
      simp only [fifo_en_enter, decide_eq_true_eq] at hen
      cases r <;> simp <;> omega
    | leave => simp only [fifo_δ_leave, List.length_tail]; omega
    | drop => simp only [fifo_δ_drop, List.length_tail]; omega

/-! ## A cycle at one point -/

/-- What a hop does in one cycle, as the goals mode reads it at the hop's point: `enter` the values
of a token that leaves the previous point and enters the hop, `offered` whether the previous point
presents a token, `valid` whether the point presents one, `gone` whether the token at the point is
over (it moves on, or is dropped), `drop` whether it is dropped. -/
structure Cycle (D : Type) where
  enter   : Option D
  offered : Bool
  valid   : Bool
  gone    : Bool
  drop    : Bool

/-- A token is over only where one is presented (the goals mode's `gone` is `takes`, or `valid` and
`drop`). -/
def Cycle.WF (c : Cycle D) : Prop := c.gone = true → c.valid = true

/-- The channel of the token that is over. -/
def Cycle.over (c : Cycle D) : Hop := if c.drop then .drop else .leave

/-- `token.<t>.order`, at a point whose queue is `q`. -/
def orderOK (q : List D) (c : Cycle D) : Prop :=
  (c.valid = false ∨ q ≠ [] ∨ c.offered = true) ∧ ¬(c.gone = true ∧ q = [] ∧ c.enter = none)

/-- `token.<t>.capacity` (`token.<t>.one` when `cap = 1`). -/
def capOK (cap : Nat) (q : List D) (c : Cycle D) : Prop :=
  ¬(c.enter.isSome = true ∧ c.gone = false ∧ q.length = cap)

/-- The ghost queue of `order` and `one` after the cycle: the oldest token leaves if it is over,
then an entering token joins the end; a token that enters an empty queue and is over in the same
cycle passes through. -/
def fifoNext (q : List D) (c : Cycle D) : List D :=
  match c.enter with
  | some d => if c.gone = true ∧ q = [] then q else (if c.gone = true then q.tail else q) ++ [d]
  | none => if c.gone = true then q.tail else q

/-- The cycle's events of the hop. -/
def fifoEvs (q : List D) (c : Cycle D) : List (Ev Hop (Option D)) :=
  match c.enter with
  | some d =>
    if c.gone = true ∧ q = [] then [(.enter, some d), (c.over, none)]
    else (if c.gone = true then [(c.over, none)] else []) ++ [(.enter, some d)]
  | none => if c.gone = true ∧ q ≠ [] then [(c.over, none)] else []

theorem fifo_over_en (cap : Nat) (q : List D) (c : Cycle D) :
    (fifo D cap).en q c.over = !q.isEmpty := by
  unfold Cycle.over; split <;> rfl

theorem fifo_over_δ (cap : Nat) (q : List D) (c : Cycle D) (r : Option D) :
    (fifo D cap).δ q c.over r = q.tail := by
  unfold Cycle.over; split <;> rfl

/-- **A cycle that passes `order`'s goals** (and `capacity`'s, with at most `cap` tokens inside) is a
valid run of `fifo D cap`, and its end state is the ghost queue's. -/
theorem fifo_cycle (cap : Nat) (hcap : 0 < cap) (q : List D) (c : Cycle D) (hq : q.length ≤ cap)
    (ho : orderOK q c) (hc : capOK cap q c) :
    (fifo D cap).Valid q (fifoEvs q c) ∧ (fifo D cap).run q (fifoEvs q c) = fifoNext q c := by
  obtain ⟨_, hgone⟩ := ho
  unfold capOK at hc
  unfold fifoEvs fifoNext
  cases he : c.enter with
  | none =>
    simp only
    by_cases hg : c.gone = true
    · cases q with
      | nil => simp [hg, he] at hgone
      | cons a q =>
        simp only [hg, ne_eq, reduceCtorEq, not_false_eq_true, and_self, if_true]
        refine ⟨⟨by rw [fifo_over_en]; rfl, trivial⟩, ?_⟩
        simp only [Spec.run, fifo_over_δ]
    · simp only [hg, false_and, if_false, Bool.false_eq_true]
      exact ⟨trivial, rfl⟩
  | some d =>
    simp only
    by_cases hg : c.gone = true
    · cases q with
      | nil =>
        simp only [hg, and_self, if_true]
        refine ⟨⟨by simp [hcap], by rw [fifo_over_en]; rfl, trivial⟩, ?_⟩
        simp only [Spec.run, fifo_δ_enter, fifo_over_δ]
        rfl
      | cons a q =>
        simp only [hg, reduceCtorEq, and_false, if_false, if_true, List.cons_append,
          List.nil_append, List.tail_cons]
        simp only [List.length_cons] at hq
        refine ⟨⟨by rw [fifo_over_en]; rfl, ?_, trivial⟩, ?_⟩
        · rw [fifo_over_δ]; simp only [List.tail_cons, fifo_en_enter, decide_eq_true_eq]; omega
        · simp only [Spec.run, fifo_over_δ, List.tail_cons, fifo_δ_enter, Option.toList_some]
    · have hlt : q.length < cap := by
        rcases Nat.lt_or_ge q.length cap with h | h
        · exact h
        · exact absurd ⟨by simp [he], by simpa using hg, by omega⟩ hc
      simp only [hg, false_and, if_false, Bool.false_eq_true, List.nil_append]
      refine ⟨⟨by simp [hlt], trivial⟩, ?_⟩
      simp [Spec.run]

theorem fifoNext_length (cap : Nat) (hcap : 0 < cap) (q : List D) (c : Cycle D)
    (hq : q.length ≤ cap) (ho : orderOK q c) (hc : capOK cap q c) :
    (fifoNext q c).length ≤ cap := by
  obtain ⟨hv, hr⟩ := fifo_cycle cap hcap q c hq ho hc
  rw [← hr]
  exact run_length cap _ q hv hq

@[simp] theorem enteredOf_append (l l' : List (Hop × (Option D × Option D))) :
    enteredOf (l ++ l') = enteredOf l ++ enteredOf l' := by
  induction l with
  | nil => rfl
  | cons e l ih => obtain ⟨c, o, r⟩ := e; simp [enteredOf, ih]

@[simp] theorem goneOf_append (l l' : List (Hop × (Option D × Option D))) :
    goneOf (l ++ l') = goneOf l ++ goneOf l' := by
  induction l with
  | nil => rfl
  | cons e l ih => obtain ⟨c, o, r⟩ := e; simp [goneOf, ih]

@[simp] theorem leftOf_append (l l' : List (Hop × (Option D × Option D))) :
    leftOf (l ++ l') = leftOf l ++ leftOf l' := by
  induction l with
  | nil => rfl
  | cons e l ih => obtain ⟨c, o, r⟩ := e; simp [leftOf, ih]

/-- The values of the token at the point that is over in the cycle (the one inside, or the one that
passes through). -/
def overValues (q : List D) (c : Cycle D) : Option D :=
  if c.gone = true then (match q with | a :: _ => some a | [] => c.enter) else none

/-- The values of the token that moves on from the point in the cycle. -/
def leaving (q : List D) (c : Cycle D) : Option D :=
  if c.drop = true then none else overValues q c

theorem enteredOf_cycle (cap : Nat) (q : List D) (c : Cycle D) :
    enteredOf ((fifo D cap).annot q (fifoEvs q c)) = c.enter.toList := by
  unfold fifoEvs Cycle.over
  cases he : c.enter <;> cases hg : c.gone <;> cases hd : c.drop <;> cases q <;>
    simp [Spec.annot, enteredOf]

theorem leftOf_cycle (cap : Nat) (q : List D) (c : Cycle D) :
    leftOf ((fifo D cap).annot q (fifoEvs q c)) = (leaving q c).toList := by
  unfold fifoEvs Cycle.over leaving overValues
  cases he : c.enter <;> cases hg : c.gone <;> cases hd : c.drop <;> cases q <;>
    simp [Spec.annot, leftOf]

theorem goneOf_cycle (cap : Nat) (q : List D) (c : Cycle D) :
    goneOf ((fifo D cap).annot q (fifoEvs q c)) = (overValues q c).toList := by
  unfold fifoEvs Cycle.over overValues
  cases he : c.enter <;> cases hg : c.gone <;> cases hd : c.drop <;> cases q <;>
    simp [Spec.annot, goneOf]

/-! ## The meaning of `order` and `one` for a unit -/

section Unit

variable {I S O : Type} {M : Model I S O}

/-- The hop's events of a unit's cycle, from its queue `α` and its reading `ev` at the point. -/
def hopEvs (α : S → List D) (ev : I → S → Cycle D) (x : I) (s : S) : List (Ev Hop (Option D)) :=
  fifoEvs (α s) (ev x s)

/-- Each cycle of the window passes `order`'s goals on a queue that follows the ghost update: the
window of the hop's events refines `fifo D cap` (and every queue on the way holds at most `cap`). -/
theorem order_window (cap : Nat) (hcap : 0 < cap) (α : S → List D) (ev : I → S → Cycle D)
    {i : Nat → I} {s : S} {R n : Nat} (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = fifoNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      orderOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        capOK cap (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    M.WindowOK (fifo D cap) α (hopEvs α ev) i s R n ∧
      ∀ k, R ≤ k → k ≤ n → (α (M.after i s k)).length ≤ cap := by
  have hlen : ∀ k, R ≤ k → k ≤ n → (α (M.after i s k)).length ≤ cap := by
    intro k hk hkn
    induction k with
    | zero => rw [show R = 0 by omega] at h0; rw [h0]; exact Nat.zero_le _
    | succ k ih =>
      rcases Nat.lt_or_ge k R with h | h
      · rw [show R = k + 1 by omega] at h0; rw [h0]; exact Nat.zero_le _
      · rw [hstep k h (by omega)]
        exact fifoNext_length cap hcap _ _ (ih h (by omega)) (hok k h (by omega)).1
          (hok k h (by omega)).2
  refine ⟨?_, hlen⟩
  intro k hk hkn
  obtain ⟨hv, hr⟩ := fifo_cycle cap hcap _ _ (hlen k hk (Nat.le_of_lt hkn)) (hok k hk hkn).1
    (hok k hk hkn).2
  exact ⟨hv, by rw [hstep k hk hkn]; exact hr.symm⟩

/-- **What `order` (and `one`) means for a unit.** Let `α` read the hop's queue from the unit's
state and `ev` the cycle at the point. If the queue is empty at cycle `R`, follows the ghost update
on every cycle up to `n`, and every such cycle passes `token.<t>.order` and `token.<t>.capacity`,
then over cycles `R .. n-1` the values that entered are those that were over followed by those
still inside, and at most `cap` tokens are inside. -/
theorem order_run (cap : Nat) (hcap : 0 < cap) (α : S → List D) (ev : I → S → Cycle D)
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = fifoNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      orderOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        capOK cap (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    enteredOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)) =
        goneOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)) ++ α (M.after i s n) ∧
      (α (M.after i s n)).length ≤ cap := by
  obtain ⟨hwin, hlen⟩ := order_window cap hcap α ev h0 hstep hok
  obtain ⟨hv, hr⟩ := Model.window_valid hn hwin
  rw [h0] at hv hr
  have := conserve cap _ [] hv
  rw [List.nil_append, hr] at this
  exact ⟨this, hlen n hn (Nat.le_refl _)⟩

/-- With no token dropped at the point, the tokens that were over are those that moved on. -/
theorem gone_left (cap : Nat) (hcap : 0 < cap) (α : S → List D) (ev : I → S → Cycle D)
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = fifoNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      orderOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        capOK cap (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hnodrop : ∀ k, R ≤ k → k < n → (ev (i k) (M.after i s k)).drop = false) :
    goneOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)) =
      leftOf ((fifo D cap).annot [] (M.evsFrom (hopEvs α ev) i s R n)) := by
  obtain ⟨win, -⟩ := order_window cap hcap α ev h0 hstep hok
  have ann := Model.annot_window win n hn (Nat.le_refl _)
  rw [h0] at ann
  rw [ann, Model.map_catFrom goneOf rfl (goneOf_append (D := D)),
    Model.map_catFrom leftOf rfl (leftOf_append (D := D))]
  apply Model.catFrom_congr
  intro k hk hkn
  simp only [hopEvs, goneOf_cycle, leftOf_cycle, leaving, hnodrop k hk hkn, Bool.false_eq_true,
    if_false]

end Unit

/-! ## `stage` -/

/-- `token.<t>.stage.<p>` and `token.<t>.overwritten.<p>`, at a point holding `q`. -/
def stageOK (q : List D) (c : Cycle D) : Prop :=
  c.valid = !q.isEmpty ∧ ¬(c.enter.isSome = true ∧ c.valid = true ∧ c.gone = false)

/-- The ghost of `stage` after the cycle: an entering token is there; else the one there stays
unless it is over. -/
def stageNext (q : List D) (c : Cycle D) : List D :=
  match c.enter with
  | some d => [d]
  | none => if c.gone = true then [] else q

/-- **`stage` is `one` whose point presents a token exactly when it holds one**: a cycle that passes
`stage`'s goals passes `order`'s and `one`'s, and the ghost of `stage` is the queue's. -/
theorem stage_cycle (q : List D) (c : Cycle D) (hq : q.length ≤ 1) (hwf : c.WF)
    (hs : stageOK q c) : orderOK q c ∧ capOK 1 q c ∧ stageNext q c = fifoNext q c := by
  obtain ⟨hv, hover⟩ := hs
  unfold Cycle.WF at hwf
  unfold orderOK capOK stageNext fifoNext
  cases q with
  | nil =>
    have hg : c.gone = false := by
      cases h : c.gone
      · rfl
      · have := hwf h; simp [hv] at this
    cases he : c.enter <;> simp [hg, hv]
  | cons a q =>
    have hq0 : q = [] := by
      cases q with
      | nil => rfl
      | cons b q => simp at hq
    subst hq0
    cases he : c.enter with
    | none => cases hg : c.gone <;> simp [hg, hv]
    | some d =>
      have hg : c.gone = true := by
        cases h : c.gone
        · exact absurd ⟨by simp [he], by simp [hv], h⟩ hover
        · rfl
      simp [hg, hv]

/-- **What `stage` means for a unit**: `order_run` with `cap = 1` from `stage`'s goals. -/
theorem stage_run {I S O : Type} {M : Model I S O} (α : S → List D) (ev : I → S → Cycle D)
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hwf : ∀ k, R ≤ k → k < n → (ev (i k) (M.after i s k)).WF)
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = stageNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n → stageOK (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    enteredOf ((fifo D 1).annot [] (M.evsFrom (hopEvs α ev) i s R n)) =
        goneOf ((fifo D 1).annot [] (M.evsFrom (hopEvs α ev) i s R n)) ++ α (M.after i s n) ∧
      (α (M.after i s n)).length ≤ 1 := by
  have hlen : ∀ k, R ≤ k → k ≤ n → (α (M.after i s k)).length ≤ 1 := by
    intro k hk hkn
    induction k with
    | zero => rw [show R = 0 by omega] at h0; rw [h0]; exact Nat.zero_le _
    | succ k ih =>
      rcases Nat.lt_or_ge k R with h | h
      · rw [show R = k + 1 by omega] at h0; rw [h0]; exact Nat.zero_le _
      · rw [hstep k h (by omega)]
        unfold stageNext
        split
        · simp
        · split
          · simp
          · exact ih h (by omega)
  have hc : ∀ k, R ≤ k → k < n → _ := fun k hk hkn =>
    stage_cycle _ _ (hlen k hk (Nat.le_of_lt hkn)) (hwf k hk hkn) (hok k hk hkn)
  exact order_run 1 Nat.one_pos α ev hn h0
    (fun k hk hkn => by rw [hstep k hk hkn]; exact (hc k hk hkn).2.2)
    (fun k hk hkn => ⟨(hc k hk hkn).1, (hc k hk hkn).2.1⟩)

/-- **A token is at the point the cycle after it entered.** -/
theorem stage_here (q : List D) (c : Cycle D) (d : D) (h : c.enter = some d) :
    stageNext q c = [d] := by
  simp [stageNext, h]

/-! ## `tag` -/

/-- The channels of a `tag` hop: per tag, a token enters, leaves or is dropped. -/
inductive TagHop (T : Type) where
  | enter (t : T)
  | leave (t : T)
  | drop (t : T)
  deriving DecidableEq

/-- Replace one tag's slot. -/
def upd {T : Type} [DecidableEq T] (m : T → Option D) (t : T) (v : Option D) : T → Option D :=
  fun x => if x = t then v else m x

/-- **`tag`**: one slot per tag. A token enters with a free tag; the token of a tag leaves or is
dropped, in any order with the other tags. -/
def tagged (D T : Type) [DecidableEq T] : Spec (T → Option D) (TagHop T) (Option D) (Option D) where
  en m c := match c with
    | .enter t => (m t).isNone
    | .leave t => (m t).isSome
    | .drop t => (m t).isSome
  out m c := match c with
    | .enter _ => none
    | .leave t => m t
    | .drop t => m t
  δ m c r := match c with
    | .enter t => upd m t r
    | .leave t => upd m t none
    | .drop t => upd m t none

variable {T : Type} [DecidableEq T]

section TagLemmas
variable {m : T → Option D} {t : T} {r : Option D}
@[simp] theorem tagged_en_enter : (tagged D T).en m (.enter t) = (m t).isNone := rfl
@[simp] theorem tagged_en_leave : (tagged D T).en m (.leave t) = (m t).isSome := rfl
@[simp] theorem tagged_en_drop : (tagged D T).en m (.drop t) = (m t).isSome := rfl
@[simp] theorem tagged_out_enter : (tagged D T).out m (.enter t) = none := rfl
@[simp] theorem tagged_out_leave : (tagged D T).out m (.leave t) = m t := rfl
@[simp] theorem tagged_out_drop : (tagged D T).out m (.drop t) = m t := rfl
@[simp] theorem tagged_δ_enter : (tagged D T).δ m (.enter t) r = upd m t r := rfl
@[simp] theorem tagged_δ_leave : (tagged D T).δ m (.leave t) r = upd m t none := rfl
@[simp] theorem tagged_δ_drop : (tagged D T).δ m (.drop t) r = upd m t none := rfl
@[simp] theorem upd_same (v : Option D) : upd m t v t = v := by simp [upd]
theorem upd_ne {x : T} (v : Option D) (h : x ≠ t) : upd m x v t = m t := by simp [upd, Ne.symm h]
end TagLemmas

/-- One event of a `tag` hop, on tag `t`: the hop's event, or none when it is another tag's. -/
def onTag1 (t : T) : TagHop T → Option D → List (Ev Hop (Option D))
  | .enter x, r => if x = t then [(.enter, r)] else []
  | .leave x, r => if x = t then [(.leave, r)] else []
  | .drop x, r => if x = t then [(.drop, r)] else []

/-- The events of one tag, as events of a hop. -/
def onTag (t : T) (u : List (Ev (TagHop T) (Option D))) : List (Ev Hop (Option D)) :=
  u.flatMap fun e => onTag1 t e.1 e.2

/-- One annotated event, on tag `t`. -/
def onTagA1 (t : T) : TagHop T → Option D × Option D → List (Hop × (Option D × Option D))
  | .enter x, e => if x = t then [(.enter, e)] else []
  | .leave x, e => if x = t then [(.leave, e)] else []
  | .drop x, e => if x = t then [(.drop, e)] else []

/-- The annotated events of one tag, as annotated events of a hop. -/
def onTagA (t : T) (l : List (TagHop T × (Option D × Option D))) : List (Hop × (Option D × Option D)) :=
  l.flatMap fun e => onTagA1 t e.1 e.2

/-- One allowed event of `tagged`, seen on tag `t`, is a valid run of `fifo D 1` from the tag's slot,
ending in its slot after the event and presenting the same value. -/
theorem tag_step (t : T) (m : T → Option D) (c : TagHop T) (r : Option D)
    (hen : (tagged D T).en m c = true) :
    (fifo D 1).Valid (m t).toList (onTag1 t c r) ∧
      (fifo D 1).run (m t).toList (onTag1 t c r) = ((tagged D T).δ m c r t).toList ∧
      (fifo D 1).annot (m t).toList (onTag1 t c r) = onTagA1 t c ((tagged D T).out m c, r) := by
  cases c with
  | enter x =>
    by_cases hx : x = t
    · subst hx
      have hm : m x = none := by simpa using hen
      simp [onTag1, onTagA1, Spec.Valid, Spec.run, Spec.annot, hm]
    · simp [onTag1, onTagA1, hx, Spec.Valid, Spec.run, Spec.annot, upd_ne _ hx]
  | leave x =>
    by_cases hx : x = t
    · subst hx
      obtain ⟨a, ha⟩ := Option.isSome_iff_exists.mp (by simpa using hen)
      simp [onTag1, onTagA1, Spec.Valid, Spec.run, Spec.annot, ha]
    · simp [onTag1, onTagA1, hx, Spec.Valid, Spec.run, Spec.annot, upd_ne _ hx]
  | drop x =>
    by_cases hx : x = t
    · subst hx
      obtain ⟨a, ha⟩ := Option.isSome_iff_exists.mp (by simpa using hen)
      simp [onTag1, onTagA1, Spec.Valid, Spec.run, Spec.annot, ha]
    · simp [onTag1, onTagA1, hx, Spec.Valid, Spec.run, Spec.annot, upd_ne _ hx]

/-- **On one tag, `tag` is `one`**: the events of tag `t` of a valid run of `tagged` are a valid run
of `fifo D 1` from that tag's slot, ending in its slot at the end, and presenting the same values. -/
theorem tag_proj (t : T) : ∀ (u : List (Ev (TagHop T) (Option D))) (m : T → Option D),
    (tagged D T).Valid m u →
    (fifo D 1).Valid (m t).toList (onTag t u) ∧
      (fifo D 1).run (m t).toList (onTag t u) = ((tagged D T).run m u t).toList ∧
      (fifo D 1).annot (m t).toList (onTag t u) = onTagA t ((tagged D T).annot m u)
  | [], _, _ => ⟨trivial, rfl, rfl⟩
  | (c, r) :: u, m, ⟨hen, hv⟩ => by
    obtain ⟨ih1, ih2, ih3⟩ := tag_proj t u _ hv
    obtain ⟨h1, h2, h3⟩ := tag_step t m c r hen
    have e1 : onTag t ((c, r) :: u) = onTag1 t c r ++ onTag t u := by simp [onTag]
    have e2 : onTagA t ((tagged D T).annot m ((c, r) :: u)) =
        onTagA1 t c ((tagged D T).out m c, r) ++ onTagA t ((tagged D T).annot ((tagged D T).δ m c r) u) := by
      simp [onTagA, Spec.annot]
    rw [e1, e2]
    refine ⟨Spec.valid_append.mpr ⟨h1, by rw [h2]; exact ih1⟩, ?_, ?_⟩
    · rw [Spec.run_append, h2, ih2]; rfl
    · rw [Spec.annot_append, h3, h2, ih3]

/-! ## A cycle at a `tag` point -/

/-- What a `tag` hop does in one cycle at its point: `enter` the tag and values of a token that
enters, `valid` whether the point presents a token, `tag` the tag it presents, `gone` whether that
token is over, `drop` whether it is dropped. -/
structure TagCycle (T D : Type) where
  enter : Option (T × D)
  valid : Bool
  tag   : T
  gone  : Bool
  drop  : Bool

/-- A token is over only where one is presented. -/
def TagCycle.WF (c : TagCycle T D) : Prop := c.gone = true → c.valid = true

/-- The channel of the token that is over. -/
def TagCycle.over (c : TagCycle T D) : TagHop T := if c.drop then .drop c.tag else .leave c.tag

/-- `token.<t>.tag.<p>` and `token.<t>.tag_reuse.<p>`, with the slots `m`: a token presented with a
tag is one inside with that tag or one entering with it now; no token enters with a tag in use,
unless the token of that tag is over in this cycle. -/
def tagOK (m : T → Option D) (c : TagCycle T D) : Prop :=
  (c.valid = false ∨ (m c.tag).isSome = true ∨ ∃ d, c.enter = some (c.tag, d)) ∧
    ∀ x d, c.enter = some (x, d) → (m x).isSome = true → c.gone = true ∧ x = c.tag

/-- A token that enters with a free tag and is over in the same cycle passes through. -/
def through (m : T → Option D) (c : TagCycle T D) (x : T) : Prop :=
  c.gone = true ∧ x = c.tag ∧ m c.tag = none

instance (m : T → Option D) (c : TagCycle T D) (x : T) : Decidable (through m c x) := by
  unfold through; exact inferInstance

/-- The ghost slots of `tag` after the cycle: the token that is over frees its tag; then an entering
token takes its tag, unless it passes through. -/
def tagNext (m : T → Option D) (c : TagCycle T D) : T → Option D :=
  let m1 := if c.gone = true then upd m c.tag none else m
  match c.enter with
  | some (x, d) => if through m c x then m1 else upd m1 x (some d)
  | none => m1

/-- The cycle's events of the hop. -/
def tagEvs (m : T → Option D) (c : TagCycle T D) : List (Ev (TagHop T) (Option D)) :=
  match c.enter with
  | some (x, d) =>
    if through m c x then [(.enter x, some d), (c.over, none)]
    else (if c.gone = true then [(c.over, none)] else []) ++ [(.enter x, some d)]
  | none => if c.gone = true ∧ (m c.tag).isSome = true then [(c.over, none)] else []

theorem tagged_over_en (m : T → Option D) (c : TagCycle T D) :
    (tagged D T).en m c.over = (m c.tag).isSome := by
  unfold TagCycle.over; split <;> rfl

theorem tagged_over_δ (m : T → Option D) (c : TagCycle T D) (r : Option D) :
    (tagged D T).δ m c.over r = upd m c.tag none := by
  unfold TagCycle.over; split <;> rfl

/-- **A cycle that passes `tag`'s goals** is a valid run of `tagged`, and its end state is the ghost
slots'. -/
theorem tag_cycle (m : T → Option D) (c : TagCycle T D) (hwf : c.WF) (ho : tagOK m c) :
    (tagged D T).Valid m (tagEvs m c) ∧ (tagged D T).run m (tagEvs m c) = tagNext m c := by
  obtain ⟨hvalid, hreuse⟩ := ho
  unfold TagCycle.WF at hwf
  unfold tagEvs tagNext
  cases he : c.enter with
  | none =>
    simp only
    by_cases hg : c.gone = true
    · have hs : (m c.tag).isSome = true := by
        rcases hvalid with h | h | ⟨d, h⟩
        · simp [hwf hg] at h
        · exact h
        · simp [he] at h
      simp only [hg, hs, and_self, if_true]
      exact ⟨⟨by rw [tagged_over_en]; exact hs, trivial⟩, by simp [Spec.run, tagged_over_δ]⟩
    · simp only [hg, false_and, if_false, Bool.false_eq_true]
      exact ⟨trivial, rfl⟩
  | some p =>
    obtain ⟨x, d⟩ := p
    simp only
    by_cases ht : through m c x
    · obtain ⟨hg, hx, hm⟩ := ht
      simp only [show through m c x from ⟨hg, hx, hm⟩, if_true, hg]
      subst hx
      refine ⟨⟨by simp [hm], by rw [tagged_over_en]; simp, trivial⟩, ?_⟩
      simp only [Spec.run, tagged_δ_enter, tagged_over_δ]
      funext y
      by_cases hy : y = c.tag <;> simp [upd, hy, hm]
    · simp only [ht, if_false]
      by_cases hg : c.gone = true
      · -- the token at the point is over, then the new one enters
        have hs : (m c.tag).isSome = true := by
          rcases hvalid with h | h | ⟨d', h⟩
          · simp [hwf hg] at h
          · exact h
          · rw [he] at h
            obtain ⟨rfl, -⟩ := Prod.mk.inj (Option.some.inj h)
            cases hmt : m c.tag with
            | none => exact absurd ⟨hg, rfl, hmt⟩ ht
            | some _ => rfl
        have hfree : (upd m c.tag none x).isNone = true := by
          by_cases hx : x = c.tag
          · subst hx; simp
          · rw [upd_ne _ (Ne.symm hx)]
            cases hmx : m x with
            | none => rfl
            | some _ =>
              have := (hreuse x d he (by simp [hmx])).2
              exact absurd this hx
        simp only [hg, if_true, List.singleton_append]
        refine ⟨⟨by rw [tagged_over_en]; exact hs, ?_, trivial⟩, ?_⟩
        · rw [tagged_over_δ]; simpa using hfree
        · simp [Spec.run, tagged_over_δ]
      · have hfree : (m x).isNone = true := by
          cases hmx : m x with
          | none => rfl
          | some _ =>
            have := (hreuse x d he (by simp [hmx])).1
            exact absurd this hg
        simp only [hg, Bool.false_eq_true, if_false, List.nil_append]
        exact ⟨⟨by simpa using hfree, trivial⟩, by simp [Spec.run]⟩

/-- **What `tag` means for a unit.** Let `α` read the hop's slots from the unit's state and `ev` the
cycle at the point. If every slot is free at cycle `R`, the slots follow the ghost update on every
cycle up to `n`, and every such cycle passes `token.<t>.tag.<p>` and `token.<t>.tag_reuse.<p>`,
then on every tag `t`, over cycles `R .. n-1`: the values that entered with `t` are those that were
over with `t` followed by the one still inside with `t` (at most one). Tokens of different tags may
be over in any order. -/
theorem tag_run {I S O : Type} {M : Model I S O} (α : S → T → Option D) (ev : I → S → TagCycle T D)
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : ∀ t, α (M.after i s R) t = none)
    (hwf : ∀ k, R ≤ k → k < n → (ev (i k) (M.after i s k)).WF)
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = tagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n → tagOK (α (M.after i s k)) (ev (i k) (M.after i s k))) (t : T) :
    let l := onTagA t ((tagged D T).annot (α (M.after i s R))
      (M.evsFrom (fun x s => tagEvs (α s) (ev x s)) i s R n))
    enteredOf l = goneOf l ++ (α (M.after i s n) t).toList := by
  have hwin : M.WindowOK (tagged D T) α (fun x s => tagEvs (α s) (ev x s)) i s R n := by
    intro k hk hkn
    obtain ⟨hv, hr⟩ := tag_cycle _ _ (hwf k hk hkn) (hok k hk hkn)
    exact ⟨hv, by rw [hstep k hk hkn]; exact hr.symm⟩
  obtain ⟨hv, hr⟩ := Model.window_valid hn hwin
  obtain ⟨p1, p2, p3⟩ := tag_proj t _ _ hv
  rw [h0 t] at p1 p2 p3
  simp only [Option.toList_none] at p1 p2 p3
  have := conserve 1 _ [] p1
  rw [List.nil_append, p2, hr, p3] at this
  exact this

end Pyrope.Token
