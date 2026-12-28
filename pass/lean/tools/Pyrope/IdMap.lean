import Pyrope.Tracker

/-!
# Tokens by identity: lanes, fork and join

`lhd formal verify` names each token of a hop that counts by its allocation number: the order in
which tokens entered the hop (inou/prp/prp2lnast_goals.cpp). The 32-bit number wraps, so a number
names one token at a time while fewer than 2^32 are in flight (`capacity`); the wrap is its
generation. The model is a map from these identities, ordered by allocation age, to where each token
is. Two extensions of the page's tokens use it:

- **Lanes.** A point with `lanes=N` holds up to `N` tokens in one cycle, lane 0 the oldest. Tokens
  enter a hop in lane order and leave it oldest first (`token.<t>.lanes.<p>`); the followed token is
  the k-th to enter, at whatever lane. `queue_law_lanes` is `Tracker.queue_law` with any number of
  tokens per cycle: what left is related one by one, in order, to the first values that entered.
- **Fork and join.** A child token starts at a parent's point (`fork=t.p`): one child of each kind
  per parent, so a child has its parent's allocation number. The parent reaches its `join` point only
  when the children with its number completed (`token.<t>.join.<p>`). `join_law`: in every run,
  every parent that joined has every child completed, and `status` places each identity in exactly
  one state, unborn, live (with the children still owed) or joined.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.IdMap

open Pyrope.Tracker

variable {α β : Type}

/-! ## Lanes -/

/-- One cycle of a hop whose points have lanes: the values of the tokens that enter, oldest first,
and the values the point shows for the tokens that leave, oldest first. -/
structure Lanes (α β : Type) where
  enter : List α
  leave : List β

/-- The values that entered before cycle `n`, oldest first. -/
def entered (c : Nat → Lanes α β) : Nat → List α
  | 0 => []
  | n + 1 => entered c n ++ (c n).enter

/-- The values that left before cycle `n`, oldest first. -/
def left (c : Nat → Lanes α β) : Nat → List β
  | 0 => []
  | n + 1 => left c n ++ (c n).leave

/-- `token.<t>.order` with lanes: no more tokens leave than entered (those of this cycle count). -/
def OrderOK (c : Nat → Lanes α β) : Prop :=
  ∀ n, (left c n).length + (c n).leave.length ≤ (entered c (n + 1)).length

/-- The claim, judged for the k-th token to enter, at the lane it leaves from. -/
def Follow (R : α → β → Prop) (c : Nat → Lanes α β) (k : Nat) : Prop :=
  ∀ n j v, (c n).leave[j]? = some v → (left c n).length + j = k →
    ∃ a, (entered c (n + 1))[k]? = some a ∧ R a v

theorem forall₂_take {R : α → β → Prop} :
    ∀ (A : List α) (B : List β), B.length ≤ A.length →
      (∀ (j : Nat) (v : β), B[j]? = some v → ∃ a, A[j]? = some a ∧ R a v) → Forall₂ R (A.take B.length) B
  | _, [], _, _ => by simp; exact .nil
  | [], _ :: _, h, _ => by simp at h
  | a :: A, b :: B, h, hj => by
    obtain ⟨a', ha', hr⟩ := hj 0 b rfl
    simp at ha'
    subst ha'
    simp only [List.length_cons, List.take_succ_cons]
    exact .cons hr (forall₂_take A B (by simp at h; omega) (fun j v hv => hj (j + 1) v (by simpa using hv)))

theorem take_add (A : List α) (m k : Nat) : A.take (m + k) = A.take m ++ (A.drop m).take k := by
  induction A generalizing m with
  | nil => simp
  | cons a t ih =>
    cases m with
    | zero => simp
    | succ m => simp [Nat.succ_add, ih]

/-- **The queue law with lanes.** -/
theorem queue_law_lanes {R : α → β → Prop} {c : Nat → Lanes α β} (ho : OrderOK c)
    (hf : ∀ k, Follow R c k) :
    ∀ n, (left c n).length ≤ (entered c n).length ∧
      Forall₂ R ((entered c n).take (left c n).length) (left c n)
  | 0 => ⟨Nat.le_refl 0, by simp [left, entered]; exact .nil⟩
  | n + 1 => by
    obtain ⟨hl, hr⟩ := queue_law_lanes ho hf n
    have hlen := ho n
    refine ⟨by simpa [left] using hlen, ?_⟩
    have hE : entered c (n + 1) = entered c n ++ (c n).enter := rfl
    have hL : left c (n + 1) = left c n ++ (c n).leave := rfl
    rw [hL, List.length_append, take_add]
    have h1 : (entered c (n + 1)).take (left c n).length = (entered c n).take (left c n).length := by
      rw [hE]; exact take_append_le hl
    rw [h1]
    apply forall₂_append hr
    apply forall₂_take
    · simp only [List.length_drop]; omega
    · intro j v hv
      obtain ⟨a, ha, hra⟩ := hf ((left c n).length + j) n j v hv rfl
      exact ⟨a, by simpa using ha, hra⟩

/-! ## Fork and join -/

/-- What happens in one cycle, by count: parents that fork (their children are allocated with
them), parents that reach the join point, and the children of each kind `κ` that complete. Parents
and the children of each kind go in allocation order. -/
structure Step (κ : Type) where
  fork : Nat
  join : Nat
  done : κ → Nat

variable {κ : Type}

/-- How many before cycle `n`. -/
def sum (f : Nat → Nat) : Nat → Nat
  | 0 => 0
  | n + 1 => sum f n + f n

theorem sum_mono (f : Nat → Nat) {m n : Nat} (h : m ≤ n) : sum f m ≤ sum f n := by
  induction h with
  | refl => exact Nat.le_refl _
  | step _ ih => exact Nat.le_trans ih (by simp [sum])

/-- `token.<t>.join.<p>` for the parent numbered `k`: when it reaches the join point, every child
with its number has completed, by the end of that cycle. -/
def JoinOK (s : Nat → Step κ) (k : Nat) : Prop :=
  ∀ n, sum (fun m => (s m).join) n ≤ k → k < sum (fun m => (s m).join) (n + 1) →
    ∀ c, k < sum (fun m => (s m).done c) (n + 1)

/-- **The join law.** If the join goal holds for every parent number, then in every run every
parent that joined has every child completed. -/
theorem join_law {s : Nat → Step κ} (hj : ∀ k, JoinOK s k) :
    ∀ n k c, k < sum (fun m => (s m).join) n → k < sum (fun m => (s m).done c) n
  | 0, k, c, h => by simp [sum] at h
  | n + 1, k, c, h => by
    by_cases hk : k < sum (fun m => (s m).join) n
    · exact Nat.lt_of_lt_of_le (join_law hj n k c hk) (sum_mono _ (Nat.le_succ n))
    · exact hj k n (by omega) h c

/-- Where the token numbered `k` is before cycle `n`. -/
inductive Status (κ : Type) where
  | unborn
  | live (owed : κ → Bool)
  | joined

/-- The identity map: each number is unborn, live (and which children it still owes) or joined. -/
def status (s : Nat → Step κ) (n k : Nat) : Status κ :=
  if k < sum (fun m => (s m).join) n then .joined
  else if k < sum (fun m => (s m).fork) n then .live (fun c => decide (sum (fun m => (s m).done c) n ≤ k))
  else .unborn

/-- A joined identity owes no child: with the join law, `status` never shows a parent that is over
while one of its children is not. -/
theorem joined_owes_none {s : Nat → Step κ} (hj : ∀ k, JoinOK s k) (n k : Nat)
    (h : status s n k = .joined) (c : κ) : k < sum (fun m => (s m).done c) n := by
  unfold status at h
  by_cases hk : k < sum (fun m => (s m).join) n
  · exact join_law hj n k c hk
  · simp only [hk, ite_false] at h
    split at h <;> cases h

/-! ## Order by age

An `order` hop after a `tag` hop keeps a map by tag: each tag holds one token at a time
(`token.<t>.tag_reuse.<p>`), with its age, the order in which it was accepted. The token at the point
is the oldest the map holds, and `token.<t>.program_order.<p>` checks that no older token is still on
its way. Here `dlv n` is the identity (age) a point delivers at cycle `n`, and `gone n i` says that
identity `i` was delivered or cancelled before cycle `n`. -/

/-- The goals of one point, as properties of a run. -/
structure AgeOK (dlv : Nat → Option Nat) (gone : Nat → Nat → Prop) : Prop where
  /-- once delivered or cancelled, always so -/
  mono : ∀ m n i, m ≤ n → gone m i → gone n i
  /-- a token delivered at `n` was not gone, and is gone from then on (its status is final) -/
  fresh : ∀ n i, dlv n = some i → ¬ gone n i
  after : ∀ n i, dlv n = some i → gone (n + 1) i
  /-- `program_order`: every older token is gone when a token is delivered -/
  older : ∀ n a, dlv n = some a → ∀ b, b < a → gone n b

/-- **Order by age.** The identities a point delivers increase, cycle after cycle. -/
theorem age_order {dlv : Nat → Option Nat} {gone : Nat → Nat → Prop} (h : AgeOK dlv gone) :
    ∀ m n a b, m < n → dlv m = some a → dlv n = some b → a < b := by
  intro m n a b hmn ha hb
  rcases Nat.lt_trichotomy a b with hlt | heq | hgt
  · exact hlt
  · subst heq
    exact absurd (h.mono (m + 1) n a hmn (h.after m a ha)) (h.fresh n a hb)
  · exact absurd (h.mono m n b (Nat.le_of_lt hmn) (h.older m a ha b hgt)) (h.fresh n b hb)

/-- The goals of a point with lanes, which delivers several identities a cycle, oldest first. -/
structure AgeLanesOK (dlv : Nat → List Nat) (gone : Nat → Nat → Prop) : Prop where
  mono : ∀ m n i, m ≤ n → gone m i → gone n i
  fresh : ∀ n i, i ∈ dlv n → ¬ gone n i
  after : ∀ n i, i ∈ dlv n → gone (n + 1) i
  /-- every older token is gone, or delivered in the same cycle -/
  older : ∀ n a, a ∈ dlv n → ∀ b, b < a → gone n b ∨ b ∈ dlv n

/-- **Order by age, with lanes.** Every identity a later cycle delivers is younger. -/
theorem age_order_lanes {dlv : Nat → List Nat} {gone : Nat → Nat → Prop} (h : AgeLanesOK dlv gone) :
    ∀ m n a b, m < n → a ∈ dlv m → b ∈ dlv n → a < b := by
  intro m n a b hmn ha hb
  rcases Nat.lt_trichotomy a b with hlt | heq | hgt
  · exact hlt
  · subst heq
    exact absurd (h.mono (m + 1) n a hmn (h.after m a ha)) (h.fresh n a hb)
  · rcases h.older m a ha b hgt with hg | hd
    · exact absurd (h.mono m n b (Nat.le_of_lt hmn) hg) (h.fresh n b hb)
    · exact absurd (h.mono (m + 1) n b hmn (h.after m b hd)) (h.fresh n b hb)

/-- **Within one tag.** If `tagOf` gives each identity its tag, the tokens of any one tag are
delivered in the order they were accepted: the k-th token of a tag before the (k+1)-th. -/
theorem tag_order {dlv : Nat → Option Nat} {gone : Nat → Nat → Prop} (h : AgeOK dlv gone) {τ : Type}
    (tagOf : Nat → τ) (g : τ) : ∀ m n a b, m < n → dlv m = some a → dlv n = some b → tagOf a = g → tagOf b = g → a < b :=
  fun m n a b hmn ha hb _ _ => age_order h m n a b hmn ha hb

/-! ## A join at any later point

The parent numbered `k` may reach its join point several hops after the fork. `joinAt n k` says it
reaches the join point at cycle `n`; `doneBy n c k` that the child of kind `c` with number `k`
finished before cycle `n`. -/

/-- **The join law by identity.** If the join goal holds for every parent number, a parent that
reached its join point has every child finished, at that cycle and after. -/
theorem join_any {κ : Type} {joinAt : Nat → Nat → Prop} {doneBy : Nat → κ → Nat → Prop}
    (mono : ∀ m n c k, m ≤ n → doneBy m c k → doneBy n c k)
    (hj : ∀ n k, joinAt n k → ∀ c, doneBy (n + 1) c k) :
    ∀ n k, joinAt n k → ∀ m, n < m → ∀ c, doneBy m c k :=
  fun n k hn m hm c => mono (n + 1) m c k hm (hj n k hn c)

#audit_axioms queue_law_lanes
#audit_axioms join_law
#audit_axioms joined_owes_none
#audit_axioms age_order
#audit_axioms age_order_lanes
#audit_axioms tag_order
#audit_axioms join_any

end Pyrope.IdMap
