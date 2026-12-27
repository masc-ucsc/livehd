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

#audit_axioms queue_law_lanes
#audit_axioms join_law
#audit_axioms joined_owes_none

end Pyrope.IdMap
