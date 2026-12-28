import Pyrope.Token
import Pyrope.Progress

/-!
# What the goals of `formal.refines` mean

`lhd formal verify --set formal.refines=<old>` checks a product unit: the old and the new version
of a unit in the same environment (lhd/lhd_formal_refines.cpp). At each point where a token leaves,
each version's event is a delivery (or a drop, or one beat of a burst); its values are the point's
data, and the drop and last-beat flags when the point has them. The product keeps a lag queue of
the events one version delivered and the other did not yet, and asserts every cycle:
- `refines.<t>` (the queue's `same`): an event of the new version is the oldest queued one, or the
  old version's event of the same cycle when the queue is empty;
- `refines.<t>.lag`: the queue never overflows its `max` slots;
- with `formal.refines_within=N`, `refines.<t>.within`: when the receiver is ready, the oldest
  queued event is delivered by the new version before it has waited `N` such cycles (`N = 0`:
  no event is ever queued).
A token that leaves by tag keeps the queue for one arbitrary tag, which may hold either version's
events (`qn`: the new version's). `formal.refines_context` writes the same goals for the caller's
tokens, with the old and the new unit inside it.

Here the goals are `SameOK`, `LagOK` and `WithinOK` (`TagSameOK` by tag) and the queue's update is
`lagNext` (`tagNext`), as the product writes them. The theorems:
- `cycle_ok`: a cycle that passes `refines.<t>` and `.lag` is a cycle of `order` (`Token.orderOK`,
  `capOK`) with the old version's event entering and the new version's leaving, the queue's
  update is `Token.fifoNext`, and the event the new version shows is the one that leaves.
- `refines_run` (**the meaning of `refines.<t>` and `.lag`**): from `Token.order_run` on the lag
  queue, the old version's events of cycles `R .. n-1` are the new version's followed by the queue,
  and the queue holds at most `max` events. `refines_prefix`: the new version's events are a prefix
  of the old one's (the same events, in the same order, never earlier) and at most `max` behind:
  the two streams are equal up to stuttering.
- `within_run`, `within_eventually` (**`.within`**): the event at the head of the queue at cycle
  `n` is delivered by the new version before the receiver is ready `N` more times; under justice
  (the receiver is ready infinitely often) it is delivered, and the value delivered is that event.
  `within_zero`: with `N = 0` the queue stays empty and the two streams are equal cycle by cycle.
- `tag_run` (**by tag**): on the followed tag, one version's events are the other's followed by the
  queue: one stream is a prefix of the other, whichever version is ahead.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Refines

open HDLProof.Theory Pyrope.Token

variable {D : Type}

/-- One cycle of the product at a point where the token leaves: each version's event, with the
values it carries, if it has one. -/
structure Cycle (D : Type) where
  old : Option D
  new : Option D

/-- The queue's oldest event leaves: the new version delivers while the queue holds one. -/
def lagPop (q : List D) (c : Cycle D) : Bool := c.new.isSome && !q.isEmpty

/-- An event joins the queue: one version's alone when the queue is empty, else the old one's. -/
def lagPush (q : List D) (c : Cycle D) : Bool :=
  if q.isEmpty then c.old.isSome != c.new.isSome else c.old.isSome

/-- The event that joins the queue: the new version's when the queue is empty and it has one. -/
def pushed (q : List D) (c : Cycle D) : Option D :=
  if q.isEmpty && c.new.isSome then c.new else c.old

/-- The lag queue after the cycle, as the product writes it. -/
def lagNext (q : List D) (c : Cycle D) : List D :=
  (if lagPop q c then q.tail else q) ++ (if lagPush q c then (pushed q c).toList else [])

/-- `refines.<t>`: the new version's event is the queue's oldest, or the old version's event of the
same cycle when the queue is empty. -/
def SameOK (q : List D) (c : Cycle D) : Prop :=
  ∀ v, c.new = some v → q.head? = some v ∨ (q = [] ∧ c.old = some v)

/-- `refines.<t>.lag`: no event joins a full queue that none leaves. -/
def LagOK (cap : Nat) (q : List D) (c : Cycle D) : Prop :=
  ¬(q.length = cap ∧ lagPush q c = true ∧ lagPop q c = false)

/-- The cycle as one of `order`: the old version's event enters, the new version's leaves. -/
def tok (c : Cycle D) : Token.Cycle D where
  enter := c.old
  offered := c.old.isSome
  valid := c.new.isSome
  gone := c.new.isSome
  drop := false

/-- **A cycle of the product is a cycle of `order`.** When it passes `refines.<t>` and `.lag`, it
passes `token.<t>.order` and `.capacity` with the old version's event entering and the new
version's leaving, the lag queue's update is the ghost queue's, and the event that leaves is the
new version's. -/
theorem cycle_ok (cap : Nat) (hcap : 0 < cap) (q : List D) (c : Cycle D) (hs : SameOK q c)
    (hl : LagOK cap q c) :
    orderOK q (tok c) ∧ capOK cap q (tok c) ∧ lagNext q c = fifoNext q (tok c) ∧
      leaving q (tok c) = c.new := by
  obtain ⟨o, n⟩ := c
  unfold SameOK at hs
  unfold LagOK at hl
  simp only at hs hl
  cases q with
  | nil =>
    cases n with
    | none =>
      cases o <;> simp [orderOK, capOK, lagNext, fifoNext, tok, lagPop, lagPush, pushed, leaving,
        overValues] <;> omega
    | some v =>
      have ho : o = some v := by
        rcases hs v rfl with h | ⟨-, h⟩
        · simp at h
        · exact h
      subst ho
      simp [orderOK, capOK, lagNext, fifoNext, tok, lagPop, lagPush, pushed, leaving, overValues]
  | cons a t =>
    cases n with
    | none =>
      cases o with
      | none => simp [orderOK, capOK, lagNext, fifoNext, tok, lagPop, lagPush, pushed, leaving,
          overValues]
      | some w =>
        simp [lagPush, lagPop] at hl
        refine ⟨by simp [orderOK, tok], ?_, by simp [lagNext, fifoNext, tok, lagPop, lagPush,
          pushed], by simp [leaving, overValues, tok]⟩
        simp [capOK, tok]
        omega
    | some v =>
      have ha : a = v := by
        rcases hs v rfl with h | ⟨h, -⟩
        · simpa using h
        · cases h
      subst ha
      cases o <;> simp [orderOK, capOK, lagNext, fifoNext, tok, lagPop, lagPush, pushed, leaving,
        overValues]

section Unit

variable {I S O : Type} {M : Model I S O}

/-- The values a per-cycle event shows over cycles `R .. n-1`, in order (a cycle with no event
shows none: a stutter). -/
def stream (M : Model I S O) (f : I → S → Option D) (i : Nat → I) (s : S) (R : Nat) (n : Nat) :
    List D :=
  M.catFrom (fun x s => (f x s).toList) i s R n

/-- **What `refines.<t>` and `.lag` mean.** Let `α` read the lag queue from the product's state and
`ev` the cycle at the point. If the queue is empty at cycle `R`, follows the product's update on
every cycle up to `n`, and every such cycle passes `refines.<t>` and `refines.<t>.lag`, then over
cycles `R .. n-1` the old version's events are the new version's followed by the queue, and the
queue holds at most `cap` events. From `Token.order_run`: the lag queue is a hop of rule `order`
whose tokens are the old version's events and leave as the new version's. -/
theorem refines_run (cap : Nat) (hcap : 0 < cap) (α : S → List D) (ev : I → S → Cycle D)
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = lagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      SameOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        LagOK cap (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    stream M (fun x s => (ev x s).old) i s R n =
        stream M (fun x s => (ev x s).new) i s R n ++ α (M.after i s n) ∧
      (α (M.after i s n)).length ≤ cap := by
  have hc : ∀ k, R ≤ k → k < n → _ := fun k hk hkn =>
    cycle_ok cap hcap _ _ (hok k hk hkn).1 (hok k hk hkn).2
  let evT := fun x s => tok (ev x s)
  have hstepT : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = fifoNext (α (M.after i s k)) (evT (i k) (M.after i s k)) :=
    fun k hk hkn => by rw [hstep k hk hkn]; exact (hc k hk hkn).2.2.1
  have hokT : ∀ k, R ≤ k → k < n →
      orderOK (α (M.after i s k)) (evT (i k) (M.after i s k)) ∧
        capOK cap (α (M.after i s k)) (evT (i k) (M.after i s k)) :=
    fun k hk hkn => ⟨(hc k hk hkn).1, (hc k hk hkn).2.1⟩
  obtain ⟨heq, hlen⟩ := order_run cap hcap α evT hn h0 hstepT hokT
  obtain ⟨win, -⟩ := order_window cap hcap α evT h0 hstepT hokT
  have ann := Model.annot_window win n hn (Nat.le_refl _)
  rw [h0] at ann
  rw [ann, Model.map_catFrom enteredOf rfl (enteredOf_append (D := D)),
    Model.map_catFrom goneOf rfl (goneOf_append (D := D))] at heq
  refine ⟨?_, hlen⟩
  have e1 : M.catFrom (fun x s => enteredOf ((fifo D cap).annot (α s) (hopEvs α evT x s))) i s R n =
      stream M (fun x s => (ev x s).old) i s R n := by
    apply Model.catFrom_congr
    intro k _ _
    simp only [hopEvs, enteredOf_cycle]
    rfl
  have e2 : M.catFrom (fun x s => goneOf ((fifo D cap).annot (α s) (hopEvs α evT x s))) i s R n =
      stream M (fun x s => (ev x s).new) i s R n := by
    apply Model.catFrom_congr
    intro k hk hkn
    simp only [hopEvs, goneOf_cycle]
    have hl := (hc k hk hkn).2.2.2
    simp only [leaving, tok, Bool.false_eq_true, if_false] at hl
    simp only [evT, tok]
    rw [hl]
  rw [e1, e2] at heq
  exact heq

/-- **The new version's events are the old one's, up to stuttering**: a prefix of them (the same
events, in the same order, never earlier), at most `cap` behind. -/
theorem refines_prefix (cap : Nat) (hcap : 0 < cap) (α : S → List D) (ev : I → S → Cycle D)
    {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n) (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = lagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      SameOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        LagOK cap (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    stream M (fun x s => (ev x s).new) i s R n <+: stream M (fun x s => (ev x s).old) i s R n ∧
      (stream M (fun x s => (ev x s).old) i s R n).length ≤
        (stream M (fun x s => (ev x s).new) i s R n).length + cap := by
  obtain ⟨heq, hlen⟩ := refines_run cap hcap α ev hn h0 hstep hok
  rw [heq]
  exact ⟨List.prefix_append _ _, by simp only [List.length_append]; omega⟩

/-! ## `.within` -/

/-- `refines.<t>.within` with `N > 0`: in a cycle where the receiver is ready, the queue's oldest
event, `age` ready cycles old before the cycle, is delivered by the new version when it would be
`N` old. -/
def WithinOK (N : Nat) (q : List D) (c : Cycle D) (ready : Bool) (age : Nat) : Prop :=
  ready = true → q ≠ [] → N ≤ age + 1 → c.new.isSome = true

theorem lagNext_ne_nil (q : List D) (c : Cycle D) (hq : q ≠ []) (hn : c.new = none) :
    lagNext q c ≠ [] := by
  cases q with
  | nil => exact absurd rfl hq
  | cons a t => simp [lagNext, lagPop, hn]

theorem lagNext_head (q : List D) (c : Cycle D) (hn : c.new = none) (hq : q ≠ []) :
    (lagNext q c).head? = q.head? := by
  cases q with
  | nil => exact absurd rfl hq
  | cons a t => simp [lagNext, lagPop, hn]

/-- **`.within`: the head of the queue is delivered within `N` ready cycles.** With `refines_run`'s
hypotheses, `ready` the receiver's readiness and `age` the ready cycles the queue's oldest event
has waited (it grows by one on each ready cycle while that event waits), and every cycle passing
`refines.<t>.within`: while the event at the head at cycle `n` is not delivered, the receiver was
ready on at most `N - age` of the cycles since `n`. -/
theorem within_run (N : Nat) (α : S → List D) (ev : I → S → Cycle D) (ready : I → S → Bool)
    (age : S → Nat) {i : Nat → I} {s : S} {R : Nat}
    (hstep : ∀ k, R ≤ k →
      α (M.after i s (k + 1)) = lagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hage : ∀ k, R ≤ k → α (M.after i s k) ≠ [] → (ev (i k) (M.after i s k)).new = none →
      age (M.after i s (k + 1)) =
        age (M.after i s k) + (if ready (i k) (M.after i s k) then 1 else 0))
    (hwin : ∀ k, R ≤ k → WithinOK N (α (M.after i s k)) (ev (i k) (M.after i s k))
      (ready (i k) (M.after i s k)) (age (M.after i s k))) :
    ∀ n, R ≤ n → α (M.after i s n) ≠ [] → ∀ L,
      (∀ j, j < L → (ev (i (n + j)) (M.after i s (n + j))).new = none) →
      Progress.countFrom (fun m => ready (i m) (M.after i s m)) n L +
          (N - age (M.after i s (n + L))) ≤ N - age (M.after i s n) := by
  intro n hn hq L hnone
  have hk : Progress.Keeps M (fun s => !(α s).isEmpty) (fun x s => (ev x s).new.isSome) i s R := by
    intro k hk hw hf
    have hq : α (M.after i s k) ≠ [] := by simpa using hw
    have hf' : (ev (i k) (M.after i s k)).new = none := by simpa using hf
    simpa [hstep k hk] using lagNext_ne_nil _ _ hq hf'
  have := Progress.within_ready (M := M) (fun s => !(α s).isEmpty) (fun x s => (ev x s).new.isSome)
    ready (fun s => N - age s) hk (fun k hk hw hf => by
      have hq : α (M.after i s k) ≠ [] := by simpa using hw
      have hf' : (ev (i k) (M.after i s k)).new = none := by simpa using hf
      rw [hage k hk hq hf']
      refine ⟨by split <;> omega, fun hr => ?_⟩
      have hlt : age (M.after i s k) + 1 < N := by
        rcases Nat.lt_or_ge (age (M.after i s k) + 1) N with h | h
        · exact h
        · have := hwin k hk hr hq h
          rw [hf'] at this; cases this
      simp only [hr, if_true]
      omega) n hn (by simpa using hq) L (fun j hj => by simp [hnone j hj])
  exact this

/-- **`.within`, under justice**: when the receiver is ready on infinitely many cycles, the event at
the head of the queue at cycle `n` is delivered by the new version at a cycle `n + L`, after at
most `N - age` ready cycles, and the value delivered is that event. -/
theorem within_eventually (N : Nat) (α : S → List D) (ev : I → S → Cycle D) (ready : I → S → Bool)
    (age : S → Nat) {i : Nat → I} {s : S} {R : Nat}
    (hstep : ∀ k, R ≤ k →
      α (M.after i s (k + 1)) = lagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hsame : ∀ k, R ≤ k → SameOK (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hage : ∀ k, R ≤ k → α (M.after i s k) ≠ [] → (ev (i k) (M.after i s k)).new = none →
      age (M.after i s (k + 1)) =
        age (M.after i s k) + (if ready (i k) (M.after i s k) then 1 else 0))
    (hwin : ∀ k, R ≤ k → WithinOK N (α (M.after i s k)) (ev (i k) (M.after i s k))
      (ready (i k) (M.after i s k)) (age (M.after i s k)))
    (hjust : ∀ n, ∃ m, n ≤ m ∧ ready (i m) (M.after i s m) = true) :
    ∀ n, R ≤ n → α (M.after i s n) ≠ [] →
      ∃ L, (ev (i (n + L)) (M.after i s (n + L))).new = (α (M.after i s n)).head? ∧
        Progress.countFrom (fun m => ready (i m) (M.after i s m)) n L ≤ N - age (M.after i s n) := by
  intro n hn hq
  have hk : Progress.Keeps M (fun s => !(α s).isEmpty) (fun x s => (ev x s).new.isSome) i s R := by
    intro k hk hw hf
    have hq : α (M.after i s k) ≠ [] := by simpa using hw
    have hf' : (ev (i k) (M.after i s k)).new = none := by simpa using hf
    simpa [hstep k hk] using lagNext_ne_nil _ _ hq hf'
  obtain ⟨L, hf, hnf, hc⟩ := Progress.eventually_ready (M := M) (fun s => !(α s).isEmpty)
    (fun x s => (ev x s).new.isSome) ready (fun s => N - age s) hk (fun k hk hw hf => by
      have hq : α (M.after i s k) ≠ [] := by simpa using hw
      have hf' : (ev (i k) (M.after i s k)).new = none := by simpa using hf
      rw [hage k hk hq hf']
      refine ⟨by split <;> omega, fun hr => ?_⟩
      have hlt : age (M.after i s k) + 1 < N := by
        rcases Nat.lt_or_ge (age (M.after i s k) + 1) N with h | h
        · exact h
        · have := hwin k hk hr hq h
          rw [hf'] at this; cases this
      simp only [hr, if_true]
      omega) hjust n hn (by simpa using hq)
  refine ⟨L, ?_, hc⟩
  -- the head stays, and stays in the queue, until it is delivered
  have hstay : ∀ j, j ≤ L → α (M.after i s (n + j)) ≠ [] ∧
      (α (M.after i s (n + j))).head? = (α (M.after i s n)).head? := by
    intro j hj
    induction j with
    | zero => exact ⟨hq, rfl⟩
    | succ j ih =>
      obtain ⟨h1, h2⟩ := ih (by omega)
      have hf' : (ev (i (n + j)) (M.after i s (n + j))).new = none := by
        simpa using hnf j (by omega)
      rw [show n + (j + 1) = n + j + 1 by omega, hstep (n + j) (by omega)]
      exact ⟨lagNext_ne_nil _ _ h1 hf', by rw [lagNext_head _ _ hf' h1, h2]⟩
  obtain ⟨h1, h2⟩ := hstay L (Nat.le_refl _)
  obtain ⟨v, hv⟩ := Option.isSome_iff_exists.mp hf
  rw [hv, ← h2]
  rcases hsame (n + L) (by omega) v hv with h | ⟨h, -⟩
  · exact h.symm
  · exact absurd h h1

/-- **`.within` with `N = 0`**: when no cycle pushes the old version's event alone (the goal
`refines.<t>.within` of `N = 0`), the queue stays empty and the two versions show the same events,
cycle by cycle. -/
theorem within_zero (α : S → List D) (ev : I → S → Cycle D) {i : Nat → I} {s : S} {R n : Nat}
    (h0 : α (M.after i s R) = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = lagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hsame : ∀ k, R ≤ k → k < n → SameOK (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hz : ∀ k, R ≤ k → k < n →
      ¬(lagPush (α (M.after i s k)) (ev (i k) (M.after i s k)) = true ∧
        (α (M.after i s k) ≠ [] ∨ (ev (i k) (M.after i s k)).new = none))) :
    ∀ k, R ≤ k → k < n → α (M.after i s k) = [] ∧
      (ev (i k) (M.after i s k)).old = (ev (i k) (M.after i s k)).new := by
  have hempty : ∀ k, R ≤ k → k ≤ n → α (M.after i s k) = [] := by
    intro k hk hkn
    induction k with
    | zero => rw [show R = 0 by omega] at h0; exact h0
    | succ k ih =>
      rcases Nat.lt_or_ge k R with h | h
      · rw [show R = k + 1 by omega] at h0; exact h0
      · have hq := ih h (by omega)
        rw [hstep k h (by omega), hq]
        have hz' := hz k h (by omega)
        have hs := hsame k h (by omega)
        rw [hq] at hz' hs
        unfold SameOK at hs
        cases ho : (ev (i k) (M.after i s k)).old <;>
          cases hn' : (ev (i k) (M.after i s k)).new <;>
          simp_all [lagNext, lagPop, lagPush, pushed]
  intro k hk hkn
  have hq := hempty k hk (by omega)
  refine ⟨hq, ?_⟩
  have hz' := hz k hk hkn
  have hs := hsame k hk hkn
  rw [hq] at hz' hs
  unfold SameOK at hs
  cases ho : (ev (i k) (M.after i s k)).old <;> cases hn' : (ev (i k) (M.after i s k)).new
  · rfl
  · rename_i v; rcases hs v hn' with h | ⟨-, h⟩
    · simp at h
    · rw [ho] at h; cases h
  · simp_all [lagPush]
  · rename_i a b; rcases hs b hn' with h | ⟨-, h⟩
    · simp at h
    · rw [ho] at h; exact h

/-! ## By tag -/

/-- The queue's oldest event leaves: the version that is behind (`qn`: the old one) catches up. -/
def tagPop (q : List D) (qn : Bool) (c : Cycle D) : Bool :=
  !q.isEmpty && (if qn then c.old.isSome else c.new.isSome)

/-- An event joins the queue: one version's alone when it is empty, else the ahead version's. -/
def tagPush (q : List D) (qn : Bool) (c : Cycle D) : Bool :=
  if q.isEmpty then c.old.isSome != c.new.isSome else (if qn then c.new.isSome else c.old.isSome)

/-- The queue holds the new version's events after the cycle. -/
def tagPn (q : List D) (qn : Bool) (c : Cycle D) : Bool := if q.isEmpty then c.new.isSome else qn

/-- The queue and its side after the cycle, as the product writes them for the followed tag. -/
def tagNext (st : List D × Bool) (c : Cycle D) : List D × Bool :=
  ((if tagPop st.1 st.2 c then st.1.tail else st.1) ++
      (if tagPush st.1 st.2 c then (if tagPn st.1 st.2 c then c.new else c.old).toList else []),
    tagPn st.1 st.2 c)

/-- `refines.<t>` by tag: an event of the version that is behind is the queue's oldest; when the
queue is empty, the two versions' events of the same cycle agree. -/
def TagSameOK (st : List D × Bool) (c : Cycle D) : Prop :=
  (∀ v, c.old = some v → st.1 ≠ [] → st.2 = true → st.1.head? = some v) ∧
    (∀ v, c.new = some v → st.1 ≠ [] → st.2 = false → st.1.head? = some v) ∧
    (∀ v w, c.old = some v → c.new = some w → st.1 = [] → w = v)

/-- `refines.<t>.lag` by tag. -/
def TagLagOK (cap : Nat) (st : List D × Bool) (c : Cycle D) : Prop :=
  ¬(st.1.length = cap ∧ tagPush st.1 st.2 c = true ∧ tagPop st.1 st.2 c = false)

/-- The law of one cycle: the version that is ahead has shown the other's events followed by the
queue. -/
def TagLaw (st : List D × Bool) (o n : List D) : Prop :=
  if st.2 then n = o ++ st.1 else o = n ++ st.1

theorem tag_cycle (cap : Nat) (st : List D × Bool) (c : Cycle D) (o n : List D)
    (hlaw : TagLaw st o n) (hs : TagSameOK st c) (hl : TagLagOK cap st c) (hlen : st.1.length ≤ cap) :
    TagLaw (tagNext st c) (o ++ c.old.toList) (n ++ c.new.toList) ∧
      (tagNext st c).1.length ≤ cap := by
  obtain ⟨q, qn⟩ := st
  obtain ⟨co, cn⟩ := c
  obtain ⟨hs1, hs2, hs3⟩ := hs
  unfold TagLagOK at hl
  unfold TagLaw at hlaw
  simp only at hs1 hs2 hs3 hl hlaw hlen
  cases q with
  | nil =>
    have hlaw' : o = n := by
      cases qn <;> simp at hlaw
      · exact hlaw
      · exact hlaw.symm
    subst hlaw'
    cases co <;> cases cn
    · simp [TagLaw, tagNext, tagPop, tagPush, tagPn]
    · simp [TagLaw, tagNext, tagPop, tagPush, tagPn] at hl ⊢; omega
    · simp [TagLaw, tagNext, tagPop, tagPush, tagPn] at hl ⊢; omega
    · rename_i v w
      have := hs3 v w rfl rfl rfl
      subst this
      simp [TagLaw, tagNext, tagPop, tagPush, tagPn]
  | cons a t =>
    simp only [List.length_cons] at hlen
    cases qn with
    | false =>
      simp only [Bool.false_eq_true, if_false] at hlaw
      subst hlaw
      cases cn with
      | none =>
        cases co
        · simp [TagLaw, tagNext, tagPop, tagPush, tagPn]; omega
        · simp [TagLaw, tagNext, tagPop, tagPush, tagPn] at hl ⊢; omega
      | some w =>
        have ha : a = w := by simpa using hs2 w rfl (by simp) rfl
        subst ha
        cases co <;> simp [TagLaw, tagNext, tagPop, tagPush, tagPn] <;> omega
    | true =>
      simp only [if_true] at hlaw
      subst hlaw
      cases co with
      | none =>
        cases cn
        · simp [TagLaw, tagNext, tagPop, tagPush, tagPn]; omega
        · simp [TagLaw, tagNext, tagPop, tagPush, tagPn] at hl ⊢; omega
      | some w =>
        have ha : a = w := by simpa using hs1 w rfl (by simp) rfl
        subst ha
        cases cn <;> simp [TagLaw, tagNext, tagPop, tagPush, tagPn] <;> omega

/-- **What `refines.<t>` means by tag.** Let `α` read the followed tag's queue and its side from the
product's state, and `ev` the two versions' events of that tag. If the queue is empty at cycle `R`,
follows the product's update and passes `refines.<t>` and `.lag` on every cycle up to `n`, then over
cycles `R .. n-1` the version that is ahead has shown the other's events followed by the queue:
on that tag, one version's events are a prefix of the other's, at most `cap` apart. -/
theorem tag_run (cap : Nat) (α : S → List D × Bool) (ev : I → S → Cycle D) {i : Nat → I} {s : S}
    {R n : Nat} (hn : R ≤ n) (h0 : (α (M.after i s R)).1 = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = tagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      TagSameOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        TagLagOK cap (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    TagLaw (α (M.after i s n)) (stream M (fun x s => (ev x s).old) i s R n)
        (stream M (fun x s => (ev x s).new) i s R n) ∧
      (α (M.after i s n)).1.length ≤ cap := by
  induction n with
  | zero =>
    rw [show R = 0 by omega] at h0
    simp only [stream, Model.catFrom, TagLaw, h0, List.append_nil]
    exact ⟨by split <;> trivial, by simp⟩
  | succ n ih =>
    rcases Nat.lt_or_ge n R with h | h
    · rw [show R = n + 1 by omega] at h0
      simp only [stream, Model.catFrom_le _ i s R (n + 1) (by omega), TagLaw, h0, List.append_nil]
      exact ⟨by split <;> trivial, by simp⟩
    · obtain ⟨hlaw, hlen⟩ := ih h (fun k hk hkn => hstep k hk (by omega))
        (fun k hk hkn => hok k hk (by omega))
      have := tag_cycle cap _ _ _ _ hlaw (hok n h (by omega)).1 (hok n h (by omega)).2 hlen
      rw [hstep n h (by omega)]
      simp only [stream, Model.catFrom_succ _ i s h]
      exact this

/-- **By tag, the two streams are equal up to stuttering**: one is a prefix of the other. -/
theorem tag_prefix (cap : Nat) (α : S → List D × Bool) (ev : I → S → Cycle D) {i : Nat → I}
    {s : S} {R n : Nat} (hn : R ≤ n) (h0 : (α (M.after i s R)).1 = [])
    (hstep : ∀ k, R ≤ k → k < n →
      α (M.after i s (k + 1)) = tagNext (α (M.after i s k)) (ev (i k) (M.after i s k)))
    (hok : ∀ k, R ≤ k → k < n →
      TagSameOK (α (M.after i s k)) (ev (i k) (M.after i s k)) ∧
        TagLagOK cap (α (M.after i s k)) (ev (i k) (M.after i s k))) :
    stream M (fun x s => (ev x s).new) i s R n <+: stream M (fun x s => (ev x s).old) i s R n ∨
      stream M (fun x s => (ev x s).old) i s R n <+: stream M (fun x s => (ev x s).new) i s R n := by
  obtain ⟨hlaw, -⟩ := tag_run cap α ev hn h0 hstep hok
  unfold TagLaw at hlaw
  split at hlaw
  · right; rw [hlaw]; exact List.prefix_append _ _
  · left; rw [hlaw]; exact List.prefix_append _ _

end Unit

end Pyrope.Refines
