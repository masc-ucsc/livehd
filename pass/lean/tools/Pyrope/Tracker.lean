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

/-! ## A hop whose tokens a `kill` may take

When `kill` takes a token only with every younger one, the tokens a kill takes from a hop are its
youngest. The goals mode then counts: the tokens that entered, less the ones that left the point and
the ones a kill took (inou/prp/prp2lnast_goals.cpp, `_cut`). Here each token has its own identity,
the order in which it entered (the solver's number with its generation), and the law is that every
token is delivered or cancelled, once, and the delivered ones in the order they entered. -/

/-- One cycle: the oldest token may leave (the point shows `leave`), then a kill takes the `cut`
youngest, then a token may enter. -/
structure KCycle (α β : Type) where
  leave : Option β
  cut : Nat
  enter : Option α

/-- The hop's tokens, oldest first, each with its identity and value, and the next identity. -/
structure KState (α : Type) where
  q : List (Nat × α)
  next : Nat

/-- The tokens left after the oldest one leaves. -/
def KState.rest (s : KState α) (c : KCycle α β) : List (Nat × α) :=
  if c.leave.isSome then s.q.drop 1 else s.q

def kstep (s : KState α) (c : KCycle α β) : KState α :=
  let q2 := (s.rest c).take ((s.rest c).length - c.cut)
  match c.enter with
  | some a => ⟨q2 ++ [(s.next, a)], s.next + 1⟩
  | none => ⟨q2, s.next⟩

/-- The run of a hop from empty. -/
def krun (c : Nat → KCycle α β) : Nat → KState α
  | 0 => ⟨[], 0⟩
  | n + 1 => kstep (krun c n) (c n)

/-- The identities delivered before cycle `n`, in the order they left. -/
def kdelivered (c : Nat → KCycle α β) : Nat → List Nat
  | 0 => []
  | n + 1 => kdelivered c n ++ (if (c n).leave.isSome then ((krun c n).q.map Prod.fst).take 1 else [])

/-- The identities cancelled before cycle `n`. -/
def kcancelled (c : Nat → KCycle α β) : Nat → List Nat
  | 0 => []
  | n + 1 => kcancelled c n ++ (((krun c n).rest (c n)).drop (((krun c n).rest (c n)).length - (c n).cut)).map Prod.fst

/-- The invariant of a run: live identities increase and are below `next`; every delivered one is
older than every live one; no cancelled one is live; delivered ones increase. -/
def KInv (s : KState α) (dl cl : List Nat) : Prop :=
  (s.q.map Prod.fst).Pairwise (· < ·) ∧ (∀ x ∈ s.q.map Prod.fst, x < s.next) ∧
    (∀ d ∈ dl, d < s.next ∧ ∀ x ∈ s.q.map Prod.fst, d < x) ∧
    (∀ e ∈ cl, e < s.next ∧ e ∉ s.q.map Prod.fst) ∧ dl.Pairwise (· < ·)

theorem take_drop_disjoint {l : List Nat} (h : l.Pairwise (· < ·)) (k x : Nat) (h1 : x ∈ l.take k) (h2 : x ∈ l.drop k) :
    False := by
  have := List.take_append_drop k l
  rw [← this] at h
  rw [List.pairwise_append] at h
  exact Nat.lt_irrefl x (h.2.2 x h1 x h2)

theorem map_take {f : β → γ} (l : List β) (k : Nat) : (l.take k).map f = (l.map f).take k := by
  induction l generalizing k with
  | nil => simp
  | cons a t ih => cases k <;> simp [ih]

theorem map_drop {f : β → γ} (l : List β) (k : Nat) : (l.drop k).map f = (l.map f).drop k := by
  induction l generalizing k with
  | nil => simp
  | cons a t ih => cases k <;> simp [ih]

theorem kinv_step (s : KState α) (dl cl : List Nat) (c : KCycle α β) (h : KInv s dl cl) :
    KInv (kstep s c) (dl ++ (if c.leave.isSome then (s.q.map Prod.fst).take 1 else []))
      (cl ++ ((s.rest c).drop ((s.rest c).length - c.cut)).map Prod.fst) := by
  obtain ⟨hs, hn, hd, hc, hdl⟩ := h
  -- the identities left after leaving, a suffix of the live ones
  have hr : (s.rest c).map Prod.fst = if c.leave.isSome then (s.q.map Prod.fst).drop 1 else s.q.map Prod.fst := by
    unfold KState.rest; split <;> simp
  have hrsub : ∀ x ∈ (s.rest c).map Prod.fst, x ∈ s.q.map Prod.fst := by
    intro x hx; rw [hr] at hx; split at hx
    · exact List.mem_of_mem_drop hx
    · exact hx
  have hrs : ((s.rest c).map Prod.fst).Pairwise (· < ·) := by
    rw [hr]; split
    · exact hs.sublist (List.drop_sublist _ _)
    · exact hs
  -- the delivered one, if any, is older than every one left
  have hlead : ∀ d ∈ (if c.leave.isSome then (s.q.map Prod.fst).take 1 else []), d < s.next ∧ ∀ x ∈ (s.rest c).map Prod.fst, d < x := by
    intro d hdm
    split at hdm
    · next hl =>
      cases hq : s.q.map Prod.fst with
      | nil => rw [hq] at hdm; simp at hdm
      | cons a t =>
        rw [hq] at hdm; simp at hdm; subst hdm
        refine ⟨hn d (by rw [hq]; simp), ?_⟩
        intro x hx
        simp only [hr, hl, ↓reduceIte, hq] at hx
        simp at hx
        rw [hq, List.pairwise_cons] at hs
        exact hs.1 x hx
    · simp at hdm
  let k := (s.rest c).length - c.cut
  have hq2 : ∀ x ∈ ((s.rest c).take k).map Prod.fst, x ∈ (s.rest c).map Prod.fst := by
    intro x hx; rw [map_take] at hx; exact List.mem_of_mem_take hx
  have hq2s : (((s.rest c).take k).map Prod.fst).Pairwise (· < ·) := by
    rw [map_take]; exact hrs.sublist (List.take_sublist _ _)
  unfold kstep
  cases he : c.enter with
  | none =>
    simp only []
    refine ⟨hq2s, fun x hx => hn x (hrsub x (hq2 x hx)), ?_, ?_, ?_⟩
    · intro d hdm
      rcases List.mem_append.mp hdm with hdm | hdm
      · exact ⟨(hd d hdm).1, fun x hx => (hd d hdm).2 x (hrsub x (hq2 x hx))⟩
      · exact ⟨(hlead d hdm).1, fun x hx => (hlead d hdm).2 x (hq2 x hx)⟩
    · intro e hem
      rcases List.mem_append.mp hem with hem | hem
      · exact ⟨(hc e hem).1, fun hx => (hc e hem).2 (hrsub e (hq2 e hx))⟩
      · rw [map_drop] at hem
        refine ⟨hn e (hrsub e (List.mem_of_mem_drop hem)), fun hx => ?_⟩
        rw [map_take] at hx
        exact take_drop_disjoint hrs k e hx hem
    · rw [List.pairwise_append]
      refine ⟨hdl, ?_, ?_⟩
      · split
        · exact (hs.sublist (List.take_sublist _ _))
        · exact List.Pairwise.nil
      · intro a ha b hb
        split at hb
        · next hl =>
          cases hq : s.q.map Prod.fst with
          | nil => rw [hq] at hb; simp at hb
          | cons x t => rw [hq] at hb; simp at hb; subst hb; exact (hd a ha).2 _ (by rw [hq]; simp)
        · simp at hb
  | some v =>
    simp only []
    have hlt : ∀ x ∈ ((s.rest c).take k).map Prod.fst, x < s.next := fun x hx => hn x (hrsub x (hq2 x hx))
    refine ⟨?_, ?_, ?_, ?_, ?_⟩
    · rw [List.map_append, List.pairwise_append]
      exact ⟨hq2s, by simp, fun a ha b hb => by simp at hb; subst hb; exact hlt a ha⟩
    · intro x hx
      rw [List.map_append] at hx
      show x < s.next + 1
      rcases List.mem_append.mp hx with hx | hx
      · exact Nat.lt_succ_of_lt (hlt x hx)
      · simp at hx; omega
    · intro d hdm
      have hd' : d < s.next ∧ ∀ x ∈ ((s.rest c).take k).map Prod.fst, d < x := by
        rcases List.mem_append.mp hdm with hdm | hdm
        · exact ⟨(hd d hdm).1, fun x hx => (hd d hdm).2 x (hrsub x (hq2 x hx))⟩
        · exact ⟨(hlead d hdm).1, fun x hx => (hlead d hdm).2 x (hq2 x hx)⟩
      refine ⟨Nat.lt_succ_of_lt hd'.1, fun x hx => ?_⟩
      rw [List.map_append] at hx
      rcases List.mem_append.mp hx with hx | hx
      · exact hd'.2 x hx
      · simp at hx; omega
    · intro e hem
      have he' : e < s.next ∧ e ∉ ((s.rest c).take k).map Prod.fst := by
        rcases List.mem_append.mp hem with hem | hem
        · exact ⟨(hc e hem).1, fun hx => (hc e hem).2 (hrsub e (hq2 e hx))⟩
        · rw [map_drop] at hem
          refine ⟨hn e (hrsub e (List.mem_of_mem_drop hem)), fun hx => ?_⟩
          rw [map_take] at hx
          exact take_drop_disjoint hrs k e hx hem
      refine ⟨Nat.lt_succ_of_lt he'.1, fun hx => ?_⟩
      rw [List.map_append] at hx
      rcases List.mem_append.mp hx with hx | hx
      · exact he'.2 hx
      · simp at hx; omega
    · rw [List.pairwise_append]
      refine ⟨hdl, ?_, ?_⟩
      · split
        · exact (hs.sublist (List.take_sublist _ _))
        · exact List.Pairwise.nil
      · intro a ha b hb
        split at hb
        · cases hq : s.q.map Prod.fst with
          | nil => rw [hq] at hb; simp at hb
          | cons x t => rw [hq] at hb; simp at hb; subst hb; exact (hd a ha).2 _ (by rw [hq]; simp)
        · simp at hb

/-- **Every run keeps the invariant.** -/
theorem kinv_run (c : Nat → KCycle α β) : ∀ n, KInv (krun c n) (kdelivered c n) (kcancelled c n)
  | 0 => by simp [KInv, krun, kdelivered, kcancelled]
  | n + 1 => kinv_step _ _ _ _ (kinv_run c n)

theorem kdelivered_mono (c : Nat → KCycle α β) {m n : Nat} (h : m ≤ n) : ∀ x ∈ kdelivered c m, x ∈ kdelivered c n := by
  induction h with
  | refl => exact fun _ hx => hx
  | step _ ih => exact fun x hx => List.mem_append_left _ (ih x hx)

theorem kcancelled_mono (c : Nat → KCycle α β) {m n : Nat} (h : m ≤ n) : ∀ x ∈ kcancelled c m, x ∈ kcancelled c n := by
  induction h with
  | refl => exact fun _ hx => hx
  | step _ ih => exact fun x hx => List.mem_append_left _ (ih x hx)

/-- **Final.** A token delivered or cancelled is never in the hop again. -/
theorem kill_final (c : Nat → KCycle α β) {m n : Nat} (h : m ≤ n) (x : Nat) (hx : x ∈ kdelivered c m ∨ x ∈ kcancelled c m) :
    x ∉ (krun c n).q.map Prod.fst := by
  obtain ⟨_, _, hd, hc, _⟩ := kinv_run c n
  rcases hx with hx | hx
  · exact fun hl => Nat.lt_irrefl x ((hd x (kdelivered_mono c h x hx)).2 x hl)
  · exact (hc x (kcancelled_mono c h x hx)).2

/-- **In order among the tokens not killed.** The delivered identities increase. -/
theorem kill_in_order (c : Nat → KCycle α β) (n : Nat) : (kdelivered c n).Pairwise (· < ·) :=
  (kinv_run c n).2.2.2.2

/-- **The oldest leaves.** Every token still in the hop is younger than every delivered one. -/
theorem kill_oldest (c : Nat → KCycle α β) (n : Nat) : ∀ d ∈ kdelivered c n, ∀ x ∈ (krun c n).q.map Prod.fst, d < x :=
  fun d hd => ((kinv_run c n).2.2.1 d hd).2

#audit_axioms queue_law
#audit_axioms queue_eq
#audit_axioms in_order
#audit_axioms len_exact
#audit_axioms kinv_run
#audit_axioms kill_final
#audit_axioms kill_in_order
#audit_axioms kill_oldest

end Pyrope.Tracker
