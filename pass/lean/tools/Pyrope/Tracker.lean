import LeanSemanticPrimitives.Projection.AxiomGate

/-!
# A hop that counts: the queue law from one followed token

For an `order` hop, `lhd formal verify` keeps no queue (inou/prp/prp2lnast_goals.cpp). It counts
the tokens that entered the hop and the tokens that left it, and it follows one token: the k-th to
enter, where k is a register that is never written. The followed token's values are recorded as it
enters. Every cycle the solver checks:
- `token.<t>.order`: no token leaves while the hop holds none and none enters;
- each claim at the hop's point, judged for the followed token when it is there, against the values
  it carried in (a FIFO's `ensures[t](head == x)`);
- `token.<t>.capacity`: fewer tokens in flight than `max`, or than the 32-bit counters tell apart.

The solver's proof holds for every value of k. This file shows what that gives for every run, however
many tokens are in flight:
- `queue_law`: when the claim relates what leaves to what entered by `R`, the values that left are
  related one by one, in order, to the first values that entered (`Forall₂`), and no more left
  than entered.
- `queue_eq`: with `R` the equality, the values that entered are the values that left followed by the
  values still owed (accepted = delivered ++ queue): no token lost, none twice, none out of order.
- `in_order`: the same law told by identities. If no entry number leaves twice, and for every
  i < j the j-th token leaves only after the i-th left, the tokens left in the order they entered:
  the numbers that left are 0, 1, …, m-1.
- `len_exact`: the 32-bit counters' difference is the number of tokens in flight while there are
  fewer than 2^32 of them, which `capacity` checks.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Tracker

/-- One cycle of a hop: the value of the token that enters, if one does, and the value the point
shows for the token that leaves, if one does. A token may enter and leave in the same cycle. -/
structure Cycle (α β : Type) where
  enter : Option α
  leave : Option β

variable {α β : Type}

/-- `R` holds between the two lists, entry by entry. -/
inductive Forall₂ (R : α → β → Prop) : List α → List β → Prop
  | nil : Forall₂ R [] []
  | cons {a : α} {b : β} {l₁ : List α} {l₂ : List β} : R a b → Forall₂ R l₁ l₂ → Forall₂ R (a :: l₁) (b :: l₂)

/-- The values that entered before cycle `n`, oldest first. -/
def entered (c : Nat → Cycle α β) : Nat → List α
  | 0 => []
  | n + 1 => entered c n ++ (c n).enter.toList

/-- The values that left before cycle `n`, oldest first. -/
def left (c : Nat → Cycle α β) : Nat → List β
  | 0 => []
  | n + 1 => left c n ++ (c n).leave.toList

/-- `token.<t>.order`: a token leaves only when one entered and has not left yet (the one that
enters in the same cycle counts). -/
def OrderOK (c : Nat → Cycle α β) : Prop :=
  ∀ n v, (c n).leave = some v → (left c n).length < (entered c (n + 1)).length

/-- The claim, judged for the k-th token to enter: when it leaves, what the point shows is related
by `R` to what it carried in. -/
def Follow (R : α → β → Prop) (c : Nat → Cycle α β) (k : Nat) : Prop :=
  ∀ n v, (c n).leave = some v → (left c n).length = k →
    ∃ a, (entered c (n + 1))[k]? = some a ∧ R a v

theorem forall₂_append {R : α → β → Prop} :
    ∀ {l₁ : List α} {l₂ : List β} {l₃ : List α} {l₄ : List β},
      Forall₂ R l₁ l₂ → Forall₂ R l₃ l₄ → Forall₂ R (l₁ ++ l₃) (l₂ ++ l₄)
  | _, _, _, _, .nil, h => h
  | _, _, _, _, .cons hab h, h' => .cons hab (forall₂_append h h')

theorem take_append_le {l₁ l₂ : List α} {n : Nat} (h : n ≤ l₁.length) :
    (l₁ ++ l₂).take n = l₁.take n := by
  induction l₁ generalizing n with
  | nil => simp at h; simp [h]
  | cons a t ih =>
    cases n with
    | zero => simp
    | succ n => simp [ih (by simp at h; omega)]

theorem take_succ_of_getElem? {l : List α} {n : Nat} {a : α} (h : l[n]? = some a) :
    l.take (n + 1) = l.take n ++ [a] := by
  induction l generalizing n with
  | nil => simp at h
  | cons b t ih =>
    cases n with
    | zero => simp at h; simp [h]
    | succ n => simp [ih (by simpa using h)]

/-- **The queue law.** If `order` holds and the claim holds for the k-th token for every k, then
before every cycle no more values left than entered, and the values that left are related by `R`,
one by one and in order, to the first values that entered. -/
theorem queue_law {R : α → β → Prop} {c : Nat → Cycle α β} (ho : OrderOK c) (hf : ∀ k, Follow R c k) :
    ∀ n, (left c n).length ≤ (entered c n).length ∧
      Forall₂ R ((entered c n).take (left c n).length) (left c n)
  | 0 => ⟨Nat.le_refl 0, by simp [left, entered]; exact .nil⟩
  | n + 1 => by
    obtain ⟨hl, hr⟩ := queue_law ho hf n
    cases hv : (c n).leave with
    | none =>
      refine ⟨?_, ?_⟩
      · simp [left, entered, hv]; omega
      · simp only [left, entered, hv, Option.toList, List.append_nil]
        rw [take_append_le hl]
        exact hr
    | some v =>
      have hlt := ho n v hv
      obtain ⟨a, ha, hra⟩ := hf (left c n).length n v hv rfl
      have hle : (left c n).length ≤ (entered c n).length := hl
      refine ⟨?_, ?_⟩
      · simp only [left, hv, Option.toList, List.length_append, List.length_cons, List.length_nil]
        exact hlt
      · have hlen : (left c (n + 1)).length = (left c n).length + 1 := by simp [left, hv]
        rw [hlen, take_succ_of_getElem? ha]
        have : (entered c (n + 1)).take (left c n).length = (entered c n).take (left c n).length := by
          simp only [entered]
          exact take_append_le hle
        rw [this]
        simp only [left, hv, Option.toList]
        exact forall₂_append hr (.cons hra .nil)

theorem forall₂_eq : ∀ {l₁ l₂ : List α}, Forall₂ (· = ·) l₁ l₂ → l₁ = l₂
  | _, _, .nil => rfl
  | _, _, .cons h t => by rw [h, forall₂_eq t]

/-- **Accepted = delivered ++ queue.** With the claim `left = entered` for every k, the values that
entered before cycle `n` are the values that left followed by the values still owed. -/
theorem queue_eq {c : Nat → Cycle α α} (ho : OrderOK c) (hf : ∀ k, Follow (· = ·) c k) (n : Nat) :
    entered c n = left c n ++ (entered c n).drop (left c n).length := by
  have h := forall₂_eq (queue_law ho hf n).2
  calc entered c n = (entered c n).take (left c n).length ++ (entered c n).drop (left c n).length :=
        (List.take_append_drop _ _).symm
    _ = left c n ++ (entered c n).drop (left c n).length := by rw [h]

/-- **In order, by identities.** `L` lists the entry numbers of the tokens that left, in the order
they left. If no number is there twice, and for every `i < j` the token numbered `j` leaves only
after the one numbered `i`, then `L` is `0, 1, …, m-1`. -/
theorem in_order (L : List Nat)
    (hnd : ∀ (p q : Nat) (hp : p < L.length) (hq : q < L.length), L[p] = L[q] → p = q)
    (hord : ∀ (i j q : Nat), i < j → L[q]? = some j → ∃ p, p < q ∧ L[p]? = some i) :
    L = List.range L.length := by
  have key : ∀ p (hp : p < L.length), L[p] = p := by
    intro p
    induction p using Nat.strongRecOn with
    | ind p ih =>
      intro hp
      have hx : L[p]? = some L[p] := List.getElem?_eq_getElem hp
      rcases Nat.lt_trichotomy L[p] p with hlt | heq | hgt
      · have hq : L[p] < L.length := Nat.lt_trans hlt hp
        have := ih L[p] hlt hq
        have := hnd L[p] p hq hp this
        omega
      · exact heq
      · obtain ⟨p', hp', hget⟩ := hord p L[p] p hgt hx
        have hp'l : p' < L.length := Nat.lt_trans hp' hp
        have h1 := ih p' hp' hp'l
        rw [List.getElem?_eq_getElem hp'l] at hget
        simp at hget
        omega
  apply List.ext_getElem (by simp)
  intro p h1 h2
  simp [key p h1]

/-- The hop's `_len`: the difference of the two 32-bit counters, which wrap, is the number of tokens
in flight while fewer than 2^32 are, which `capacity` keeps. -/
theorem len_exact (acc del : Nat) (h : del ≤ acc) (hc : acc - del < 4294967296) :
    (acc % 4294967296 + 4294967296 - del % 4294967296) % 4294967296 = acc - del := by
  omega

#audit_axioms queue_law
#audit_axioms queue_eq
#audit_axioms in_order
#audit_axioms len_exact

end Pyrope.Tracker
