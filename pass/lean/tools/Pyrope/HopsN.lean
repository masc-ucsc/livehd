import Pyrope.Hops
import HDLProof.Theory.WireN

/-!
# A chain of hops: the wired product of `N` queues is one queue

`Hops.lean` composes two hops by their conservation laws. This file composes any number `N ≥ 1` of
hops in a row, each `order`, `one` or `stage` (a `fifo` of its own capacity), by HDLProof's wired
product of `N` channel specs (`HDLProof.Theory.WireN`), and shows the product refines one queue
whose capacity is the sum.

- `chainPD N`: the chain wiring. Product channel `0`: a token enters the first hop (from the
  environment); `k` for `0 < k < N`: the token that leaves hop `k-1` enters hop `k` (a wire; the
  value hop `k` takes is the one hop `k-1` presents); `N`: the last hop's token moves on; `N+1`: it
  is dropped. Nothing is dropped between hops.
- `chainSpec caps N`: `Spec.prodN` of the hops' `fifo D (caps k)` over that wiring.
- `chain_refines`: `chainSpec` refines `fifo D (capSum caps N)` (HDLProof's `SpecRefines`, with the
  invariant "each hop holds at most its capacity"). Its map reads the product's state as one queue,
  the last hop's tokens first (`inside`); entering and leaving the chain are the queue's own events,
  a token moving between two hops is a stutter.
- `chainEvs`: a cycle of a unit, as product events. Each hop's events of the cycle (`fifoEvs`) are
  in the order its queue needs: when the hop is empty a passing token enters before it leaves, else
  the oldest leaves first. `chainEvs` orders the wires so that every hop sees its own order.
- `chain_run` (**`N` hops in a row, for a unit**): when each hop meets `order_run`'s hypotheses and
  in every cycle the token entering hop `k + 1` is the one leaving hop `k` (none dropped between),
  the unit's run refines the wired product (HDLProof's `Exec.prodN_refines`) and, through
  `chain_refines`, one queue of capacity `capSum caps N` (`Exec.map_refines`). Over cycles
  `R .. n-1` the values that entered the first hop are those that were over at the last point
  followed by every hop's queue (the last hop's first), and at most `capSum caps N` tokens are in
  the chain.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Hops

open HDLProof.Theory Pyrope.Token

variable {D : Type}

/-- The chain wiring of `N` hops. -/
def chainPD (N : Nat) (k : Nat) : Option (PDesc Hop (Option D) (Option D)) :=
  if k = 0 then some (.solo 0 .enter)
  else if k < N then some (.wire (k - 1) .leave k .enter (fun o _ => o))
  else if k = N then some (.solo (N - 1) .leave)
  else if k = N + 1 then some (.solo (N - 1) .drop)
  else none

theorem chainPD_wf (N : Nat) : WellFormed (chainPD (D := D) N) := by
  intro k i c j d f h
  unfold chainPD at h
  split at h
  · cases h
  · split at h
    · cases h; omega
    · split at h
      · cases h
      · split at h <;> cases h

/-- The chain: the wired product of the hops' queues. -/
def chainSpec (caps : Nat → Nat) (N : Nat) : Spec (Nat → List D) Nat (Option D) (Option D) :=
  Spec.prodN (fun k => fifo D (caps k)) (chainPD N)

/-- The tokens in the first `k` hops, as one queue: hop `k-1`'s first (the oldest). -/
def inside (σ : Nat → List D) : Nat → List D
  | 0 => []
  | k + 1 => σ k ++ inside σ k

/-- The sum of the first `k` capacities. -/
def capSum (caps : Nat → Nat) : Nat → Nat
  | 0 => 0
  | k + 1 => caps k + capSum caps k

theorem inside_congr (σ τ : Nat → List D) :
    ∀ k, (∀ j, j < k → σ j = τ j) → inside σ k = inside τ k
  | 0, _ => rfl
  | k + 1, h => by
    simp only [inside]
    rw [h k (Nat.lt_succ_self k), inside_congr σ τ k (fun j hj => h j (by omega))]

theorem inside_length_le (caps : Nat → Nat) (σ : Nat → List D) :
    ∀ k, (∀ j, j < k → (σ j).length ≤ caps j) → (inside σ k).length ≤ capSum caps k
  | 0, _ => Nat.le_refl _
  | k + 1, h => by
    simp only [inside, capSum, List.length_append]
    have := inside_length_le caps σ k (fun j hj => h j (by omega))
    have := h k (Nat.lt_succ_self k)
    omega

/-- A token entering the first hop joins the end of the queue. -/
theorem inside_upd_zero (σ : Nat → List D) (x : List D) :
    ∀ k, 0 < k → inside (HDLProof.Theory.upd σ 0 (σ 0 ++ x)) k = inside σ k ++ x
  | 0, h => absurd h (Nat.lt_irrefl 0)
  | 1, _ => by simp [inside, HDLProof.Theory.upd]
  | k + 2, _ => by
    have ih := inside_upd_zero σ x (k + 1) (by omega)
    show (HDLProof.Theory.upd σ 0 (σ 0 ++ x)) (k + 1) ++ inside (HDLProof.Theory.upd σ 0 (σ 0 ++ x)) (k + 1) =
      (σ (k + 1) ++ inside σ (k + 1)) ++ x
    rw [ih, show (HDLProof.Theory.upd σ 0 (σ 0 ++ x)) (k + 1) = σ (k + 1) by
      simp [HDLProof.Theory.upd], List.append_assoc]

/-- A token moving from hop `j` to hop `j + 1` keeps the queue. -/
theorem inside_move (σ : Nat → List D) (j : Nat) (a : D) (t : List D) (hj : σ j = a :: t) :
    ∀ k, j + 1 < k → inside (HDLProof.Theory.upd (HDLProof.Theory.upd σ j t) (j + 1) (σ (j + 1) ++ [a])) k = inside σ k
  | 0, h => absurd h (by omega)
  | k + 1, h => by
    simp only [inside]
    by_cases hk : k = j + 1
    · subst hk
      have e1 : inside (HDLProof.Theory.upd (HDLProof.Theory.upd σ j t) (j + 1) (σ (j + 1) ++ [a])) (j + 1) =
          t ++ inside σ j := by
        simp only [inside]
        rw [inside_congr _ σ j (fun i hi => by
          simp only [HDLProof.Theory.upd]; rw [if_neg (by omega), if_neg (by omega)])]
        simp [HDLProof.Theory.upd]
      rw [e1]
      simp only [inside, hj, HDLProof.Theory.upd_same]
      simp
    · rw [show (HDLProof.Theory.upd (HDLProof.Theory.upd σ j t) (j + 1) (σ (j + 1) ++ [a])) k = σ k by
        simp only [HDLProof.Theory.upd]; rw [if_neg (by omega), if_neg (by omega)]]
      rw [inside_move σ j a t hj k (by omega)]

/-- The token of the last hop leaving is the queue's oldest leaving. -/
theorem inside_upd_last (σ : Nat → List D) (N : Nat) (x : List D) :
    inside (HDLProof.Theory.upd σ N x) (N + 1) = x ++ inside σ N := by
  simp only [inside, HDLProof.Theory.upd_same]
  rw [inside_congr _ σ N (fun i hi => by simp [HDLProof.Theory.upd]; omega)]

theorem inside_length_lt0 (caps : Nat → Nat) (σ : Nat → List D) :
    ∀ k, 0 < k → (∀ j, j < k → (σ j).length ≤ caps j) → (σ 0).length < caps 0 →
      (inside σ k).length < capSum caps k
  | 0, h, _, _ => absurd h (Nat.lt_irrefl 0)
  | 1, _, _, h0 => by simp [inside, capSum]; exact h0
  | k + 2, _, h, h0 => by
    have ih := inside_length_lt0 caps σ (k + 1) (by omega) (fun j hj => h j (by omega)) h0
    have := h (k + 1) (by omega)
    simp only [inside, capSum, List.length_append] at ih ⊢
    omega

theorem inside_ne_nil (σ : Nat → List D) (N : Nat) (h : σ N ≠ []) : inside σ (N + 1) ≠ [] := by
  simp only [inside]
  intro he
  exact h (List.append_eq_nil_iff.mp he).1

theorem inside_head (σ : Nat → List D) (N : Nat) (h : σ N ≠ []) :
    (inside σ (N + 1)).head? = (σ N).head? := by
  simp only [inside]
  cases hN : σ N with
  | nil => exact absurd hN h
  | cons a t => simp

theorem inside_tail (σ : Nat → List D) (N : Nat) (h : σ N ≠ []) :
    (inside σ (N + 1)).tail = (σ N).tail ++ inside σ N := by
  simp only [inside]
  cases hN : σ N with
  | nil => exact absurd hN h
  | cons a t => simp

/-- The kinds of the chain's channels. -/
theorem chainPD_cases (N k : Nat) (hN : 0 < N) :
    (k = 0 ∧ chainPD (D := D) N k = some (.solo 0 .enter)) ∨
    (0 < k ∧ k < N ∧ chainPD (D := D) N k = some (.wire (k - 1) .leave k .enter (fun o _ => o))) ∨
    (k = N ∧ chainPD (D := D) N k = some (.solo (N - 1) .leave)) ∨
    (k = N + 1 ∧ chainPD (D := D) N k = some (.solo (N - 1) .drop)) ∨
    (N + 1 < k ∧ chainPD (D := D) N k = none) := by
  unfold chainPD
  by_cases h0 : k = 0
  · left; exact ⟨h0, by simp [h0]⟩
  · by_cases h1 : k < N
    · right; left; exact ⟨by omega, h1, by simp [h0, h1]⟩
    · by_cases h2 : k = N
      · right; right; left; exact ⟨h2, by simp [h1, h2]; omega⟩
      · by_cases h3 : k = N + 1
        · right; right; right; left; exact ⟨h3, by simp [h0, h1, h2, h3]⟩
        · right; right; right; right; exact ⟨by omega, by simp [h0, h1, h2, h3]⟩

/-- Each hop holds at most its capacity. -/
def CapsOK (caps : Nat → Nat) (N : Nat) (σ : Nat → List D) : Prop :=
  ∀ j, j < N → (σ j).length ≤ caps j

/-- The product's events as the one queue's: entering and leaving the chain are its own events, a
token moving between two hops a stutter. -/
def chainDec (N : Nat) (_ : Nat → List D) (e : Ev Nat (Option D)) : List (Ev Hop (Option D)) :=
  if e.1 = 0 then [(.enter, e.2)]
  else if e.1 < N then []
  else if e.1 = N then [(.leave, e.2)]
  else if e.1 = N + 1 then [(.drop, e.2)]
  else []

/-- **The chain refines one queue of the summed capacity.** -/
def chain_refines (caps : Nat → Nat) (N : Nat) (hN : 0 < N) :
    SpecRefines (chainSpec (D := D) caps N) (fifo D (capSum caps N)) (CapsOK caps N) where
  π σ := inside σ N
  dec := chainDec N
  pres := by
    intro σ k r hP hen j hj
    rcases chainPD_cases (D := D) N k hN with ⟨hk, hp⟩ | ⟨hk0, hkN, hp⟩ | ⟨hk, hp⟩ | ⟨hk, hp⟩ |
      ⟨hk, hp⟩ <;> simp only [chainSpec, Spec.prodN, hp] at hen ⊢
    · by_cases hj0 : j = 0
      · subst hj0
        simp only [HDLProof.Theory.upd_same, fifo_δ_enter, List.length_append]
        simp only [fifo_en_enter, decide_eq_true_eq] at hen
        cases r <;> simp <;> omega
      · rw [HDLProof.Theory.upd_ne _ _ hj0]; exact hP j hj
    · simp only [Bool.and_eq_true, fifo_en_leave, fifo_en_enter, decide_eq_true_eq] at hen
      by_cases hjk : j = k
      · subst hjk
        simp only [HDLProof.Theory.upd_same, fifo_δ_enter, List.length_append]
        cases h : σ (j - 1) <;> simp <;> omega
      · rw [HDLProof.Theory.upd_ne _ _ hjk]
        by_cases hjk1 : j = k - 1
        · subst hjk1
          simp only [HDLProof.Theory.upd_same, fifo_δ_leave, List.length_tail]
          have := hP (k - 1) hj; omega
        · rw [HDLProof.Theory.upd_ne _ _ hjk1]; exact hP j hj
    · by_cases hjN : j = N - 1
      · subst hjN
        simp only [HDLProof.Theory.upd_same, fifo_δ_leave, List.length_tail]
        have := hP (N - 1) hj; omega
      · rw [HDLProof.Theory.upd_ne _ _ hjN]; exact hP j hj
    · by_cases hjN : j = N - 1
      · subst hjN
        simp only [HDLProof.Theory.upd_same, fifo_δ_drop, List.length_tail]
        have := hP (N - 1) hj; omega
      · rw [HDLProof.Theory.upd_ne _ _ hjN]; exact hP j hj
    · cases hen
  step := by
    intro σ k r hP hen
    obtain ⟨N', rfl⟩ : ∃ N', N = N' + 1 := ⟨N - 1, by omega⟩
    rcases chainPD_cases (D := D) (N' + 1) k hN with ⟨hk, hp⟩ | ⟨hk0, hkN, hp⟩ | ⟨hk, hp⟩ |
      ⟨hk, hp⟩ | ⟨hk, hp⟩ <;> simp only [chainSpec, Spec.prodN, hp] at hen ⊢
    · subst hk
      simp only [chainDec, if_true]
      simp only [fifo_en_enter, decide_eq_true_eq] at hen
      refine ⟨⟨?_, trivial⟩, ?_⟩
      · simp only [fifo_en_enter, decide_eq_true_eq]
        exact inside_length_lt0 caps σ (N' + 1) (by omega) hP hen
      · simp only [Spec.run, fifo_δ_enter]
        exact inside_upd_zero σ r.toList (N' + 1) (by omega)
    · simp only [chainDec, show k ≠ 0 by omega, hkN, if_false, if_true]
      simp only [Bool.and_eq_true, fifo_en_leave, fifo_en_enter, decide_eq_true_eq] at hen
      refine ⟨trivial, ?_⟩
      simp only [Spec.run, fifo_δ_leave, fifo_δ_enter, fifo_out_leave]
      obtain ⟨hne, -⟩ := hen
      obtain ⟨j, rfl⟩ : ∃ j, k = j + 1 := ⟨k - 1, by omega⟩
      simp only [Nat.add_sub_cancel] at hne ⊢
      cases h : σ j with
      | nil => rw [h] at hne; cases hne
      | cons a t =>
        simp only [List.tail_cons, List.head?_cons, Option.toList_some]
        exact inside_move σ j a t h (N' + 1) hkN
    · subst hk
      simp only [chainDec, show N' + 1 ≠ 0 by omega, Nat.lt_irrefl, if_false, if_true]
      simp only [fifo_en_leave, Nat.add_sub_cancel] at hen ⊢
      have hne : σ N' ≠ [] := by intro h; rw [h] at hen; cases hen
      refine ⟨⟨by simpa using inside_ne_nil σ N' hne, trivial⟩, ?_⟩
      simp only [Spec.run, fifo_δ_leave]
      rw [inside_upd_last, inside_tail σ N' hne]
    · subst hk
      simp only [chainDec, show N' + 1 + 1 ≠ 0 by omega, show ¬ (N' + 1 + 1 < N' + 1) by omega,
        show N' + 1 + 1 ≠ N' + 1 by omega, if_false, if_true]
      simp only [fifo_en_drop, Nat.add_sub_cancel] at hen ⊢
      have hne : σ N' ≠ [] := by intro h; rw [h] at hen; cases hen
      refine ⟨⟨by simpa using inside_ne_nil σ N' hne, trivial⟩, ?_⟩
      simp only [Spec.run, fifo_δ_drop]
      rw [inside_upd_last, inside_tail σ N' hne]
    · cases hen

/-! ## A cycle of a unit as events of the chain -/

section Proj

variable (caps : Nat → Nat) (N : Nat)

theorem projN_append (j : Nat) : ∀ (u v : List (Ev Nat (Option D))) (σ : Nat → List D),
    projN (fun k => fifo D (caps k)) (chainPD N) j σ (u ++ v) =
      projN (fun k => fifo D (caps k)) (chainPD N) j σ u ++
        projN (fun k => fifo D (caps k)) (chainPD N) j ((chainSpec caps N).run σ u) v
  | [], _, _ => rfl
  | (k, r) :: u, v, σ => by
    simp only [List.cons_append, projN]
    rw [projN_append j u v]
    split <;> (try split) <;> (try split) <;> simp [chainSpec, Spec.run]

/-- The events of the chain in a list touch only hops at or above `m`. -/
def Above (N m : Nat) (u : List (Ev Nat (Option D))) : Prop :=
  ∀ e ∈ u, (e.1 = 0 → m = 0) ∧ (0 < e.1 → e.1 < N → m + 1 ≤ e.1) ∧ (N ≤ e.1 → m + 1 ≤ N)

theorem projN_below (hN : 0 < N) (j : Nat) : ∀ (u : List (Ev Nat (Option D))) (m : Nat) (σ : Nat → List D),
    Above N m u → j < m →
      projN (fun k => fifo D (caps k)) (chainPD N) j σ u = [] ∧ (chainSpec caps N).run σ u j = σ j
  | [], _, _, _, _ => ⟨rfl, rfl⟩
  | (k, r) :: u, m, σ, hab, hj => by
    have h1 := hab (k, r) (List.mem_cons_self ..)
    have ih := projN_below hN j u m ((chainSpec caps N).δ σ k r)
      (fun e he => hab e (List.mem_cons_of_mem _ he)) hj
    simp only at h1
    have hδ : (chainSpec caps N).δ σ k r j = σ j := by
      rcases chainPD_cases (D := D) N k hN with ⟨hk, hp⟩ | ⟨hk0, hkN, hp⟩ | ⟨hk, hp⟩ | ⟨hk, hp⟩ |
        ⟨hk, hp⟩ <;> simp only [chainSpec, Spec.prodN, hp]
      · have := h1.1 hk; omega
      · have := h1.2.1 hk0 hkN
        rw [HDLProof.Theory.upd_ne _ _ (show j ≠ k by omega), HDLProof.Theory.upd_ne _ _ (show j ≠ k - 1 by omega)]
      · have := h1.2.2 (by omega)
        rw [HDLProof.Theory.upd_ne _ _ (show j ≠ N - 1 by omega)]
      · have := h1.2.2 (by omega)
        rw [HDLProof.Theory.upd_ne _ _ (show j ≠ N - 1 by omega)]
    refine ⟨?_, ?_⟩
    · simp only [projN]
      rcases chainPD_cases (D := D) N k hN with ⟨hk, hp⟩ | ⟨hk0, hkN, hp⟩ | ⟨hk, hp⟩ | ⟨hk, hp⟩ |
        ⟨hk, hp⟩ <;> simp only [hp]
      · have := h1.1 hk; rw [if_neg (by omega)]; exact ih.1
      · have := h1.2.1 hk0 hkN; rw [if_neg (by omega), if_neg (by omega)]; exact ih.1
      · have := h1.2.2 (by omega); rw [if_neg (by omega)]; exact ih.1
      · have := h1.2.2 (by omega); rw [if_neg (by omega)]; exact ih.1
      · exact ih.1
    · show (chainSpec caps N).run ((chainSpec caps N).δ σ k r) u j = σ j
      rw [ih.2, hδ]

end Proj

variable {I S O : Type}

/-- The event of a token entering hop `k`, when one does: from the environment for the first hop,
from the wire for the others. -/
def wIn (c : Nat → Cycle D) (k : Nat) : List (Ev Nat (Option D)) :=
  match (c k).enter with
  | some d => if k = 0 then [(0, some d)] else [(k, none)]
  | none => []

/-- The event of the last hop's token moving on or being dropped, when one does. -/
def wOut (N : Nat) (q : Nat → List D) (c : Nat → Cycle D) : List (Ev Nat (Option D)) :=
  if (overValues (q (N - 1)) (c (N - 1))).isSome then [(if (c (N - 1)).drop then N + 1 else N, none)]
  else []

/-- The events of hops `k ..` in one cycle (`f = N - k`): a hop that is empty takes its entering
token before passing it on; any other passes its oldest token on first. -/
def chainAux (N : Nat) (q : Nat → List D) (c : Nat → Cycle D) : Nat → Nat → List (Ev Nat (Option D))
  | 0, _ => wOut N q c
  | f + 1, k => if (q k).isEmpty then wIn c k ++ chainAux N q c f (k + 1)
    else chainAux N q c f (k + 1) ++ wIn c k

/-- **A cycle of the unit as the chain's events**, from each hop's queue `q k` and cycle `c k`. -/
def chainEvs (N : Nat) (q : Nat → List D) (c : Nat → Cycle D) : List (Ev Nat (Option D)) :=
  chainAux N q c N 0

section ChainProj

variable (caps : Nat → Nat) (N : Nat) (q : Nat → List D) (c : Nat → Cycle D)

local notation "PJ" => projN (fun k => fifo D (caps k)) (chainPD N)

theorem wIn_facts (k : Nat) (hk : k < N) (σ : Nat → List D)
    (h2 : 0 < k → ∀ v, (c k).enter = some v → (σ (k - 1)).head? = some v) :
    PJ k σ (wIn c k) = (match (c k).enter with | some d => [(Hop.enter, some d)] | none => []) ∧
    (0 < k → PJ (k - 1) σ (wIn c k) = if (c k).enter.isSome then [(Hop.leave, none)] else []) ∧
    (chainSpec caps N).run σ (wIn c k) k = σ k ++ (c k).enter.toList ∧
    Above N (k - 1) (wIn c k) ∧
    (∀ j, k < j → PJ j σ (wIn c k) = [] ∧ (chainSpec caps N).run σ (wIn c k) j = σ j) ∧
    (∀ e ∈ wIn c k, (chainPD (D := D) N e.1).isSome) := by
  unfold wIn
  cases he : (c k).enter with
  | none =>
    refine ⟨rfl, fun _ => rfl, by simp [Spec.run], fun e he => by simp at he,
      fun j _ => ⟨rfl, rfl⟩, fun e he => by simp at he⟩
  | some d =>
    by_cases hk0 : k = 0
    · subst hk0
      have hp : chainPD (D := D) N 0 = some (.solo 0 .enter) := by simp [chainPD]
      refine ⟨by simp [projN, hp], fun h => absurd h (Nat.lt_irrefl 0), ?_, ?_, ?_, ?_⟩
      · simp [Spec.run, chainSpec, Spec.prodN, hp, HDLProof.Theory.upd_same]
      · intro e he; simp at he; subst he
        exact ⟨fun _ => rfl, fun h => absurd h (Nat.lt_irrefl 0), fun h => absurd h (by omega)⟩
      · intro j hj
        refine ⟨by simp [projN, hp, show 0 ≠ j by omega], ?_⟩
        simp [Spec.run, chainSpec, Spec.prodN, hp, HDLProof.Theory.upd_ne _ _ (show j ≠ 0 by omega)]
      · intro e he; simp at he; subst he; simp [hp]
    · have hp : chainPD (D := D) N k = some (.wire (k - 1) .leave k .enter (fun o _ => o)) := by
        simp [chainPD, hk0, hk]
      have hv := h2 (by omega) d he
      simp only [hk0, if_false]
      refine ⟨?_, ?_, ?_, ?_, ?_, ?_⟩
      · simp only [projN, hp, show k - 1 ≠ k by omega, if_false, if_true, fifo_out_leave, hv]
      · intro _
        simp only [projN, hp, if_true, Option.isSome_some]
      · simp only [Spec.run, chainSpec, Spec.prodN, hp, HDLProof.Theory.upd_same, fifo_δ_enter,
          fifo_out_leave, hv, Option.toList_some]
      · intro e he; simp at he; subst he
        exact ⟨fun h => absurd h hk0, fun _ _ => by omega, fun h => absurd h (by omega)⟩
      · intro j hj
        refine ⟨by simp [projN, hp, show k - 1 ≠ j by omega, show k ≠ j by omega], ?_⟩
        simp only [Spec.run, chainSpec, Spec.prodN, hp]
        rw [HDLProof.Theory.upd_ne _ _ (show j ≠ k by omega),
          HDLProof.Theory.upd_ne _ _ (show j ≠ k - 1 by omega)]
      · intro e he; simp at he; subst he; simp [hp]

theorem above_mono {m m' : Nat} (h : m' ≤ m) {u : List (Ev Nat (Option D))} (hu : Above N m u) :
    Above N m' u := by
  intro e he
  obtain ⟨h1, h2, h3⟩ := hu e he
  refine ⟨fun h0 => ?_, fun a b => ?_, fun a => ?_⟩
  · have := h1 h0; omega
  · have := h2 a b; omega
  · have := h3 a; omega

theorem above_append {m : Nat} {u v : List (Ev Nat (Option D))} (hu : Above N m u)
    (hv : Above N m v) : Above N m (u ++ v) := by
  intro e he
  rcases List.mem_append.mp he with h | h
  · exact hu e h
  · exact hv e h

/-- **Each hop sees its own events in the chain's events of a cycle.** For hops `k ..` (`f = N - k`):
from any product state that holds the hops' queues from `k` on, and whose hop `k - 1` presents the
token entering hop `k`, the events project onto each hop `i ≥ k` as its `fifoEvs`, onto hop `k - 1`
as its token moving on, and touch no hop below. -/
theorem chain_proj (hN : 0 < N)
    (hlink : ∀ k, 0 < k → k < N → (c k).enter = overValues (q (k - 1)) (c (k - 1)))
    (hnodrop : ∀ k, k + 1 < N → (c k).drop = false) :
    ∀ f k, k + f = N → ∀ σ : Nat → List D, (∀ j, k ≤ j → j < N → σ j = q j) →
      (0 < k → k < N → ∀ v, (c k).enter = some v → (σ (k - 1)).head? = some v) →
      (∀ i, k ≤ i → i < N → PJ i σ (chainAux N q c f k) = fifoEvs (q i) (c i)) ∧
      (0 < k → PJ (k - 1) σ (chainAux N q c f k) =
        (if (overValues (q (k - 1)) (c (k - 1))).isSome then [((c (k - 1)).over, none)] else [])) ∧
      Above N (k - 1) (chainAux N q c f k) ∧
      (∀ e ∈ chainAux N q c f k, (chainPD (D := D) N e.1).isSome) := by
  intro f
  induction f with
  | zero =>
    intro k hk σ _ _
    simp only [Nat.add_zero] at hk
    subst hk
    have hp1 : chainPD (D := D) k k = some (.solo (k - 1) .leave) := by
      simp [chainPD] <;> omega
    have hp2 : chainPD (D := D) k (k + 1) = some (.solo (k - 1) .drop) := by
      simp [chainPD] <;> omega
    simp only [chainAux, wOut]
    refine ⟨fun i h1 h2 => absurd h2 (by omega), fun _ => ?_, ?_, ?_⟩
    · split
      · cases hd : (c (k - 1)).drop
        · simp [projN, hp1, Cycle.over, hd]
        · simp [projN, hp2, Cycle.over, hd]
      · rfl
    · intro e he
      split at he
      · simp at he; subst he
        cases hd : (c (k - 1)).drop
        · exact ⟨fun h => by simp [hd] at h; omega, fun _ h => by simp [hd] at h,
            fun _ => by omega⟩
        · exact ⟨fun h => by simp [hd] at h, fun _ h => by simp [hd] at h; omega,
            fun _ => by omega⟩
      · simp at he
    · intro e he
      split at he
      · simp at he; subst he
        cases hd : (c (k - 1)).drop
        · simp [hp1]
        · simp [hp2]
      · simp at he
  | succ f ih =>
    intro k hk σ h1 h2
    have hkN : k < N := by omega
    have wf := wIn_facts caps N c k hkN
    simp only [chainAux]
    split
    · -- hop `k` is empty: its entering token first
      rename_i hq
      have hqk : q k = [] := List.isEmpty_iff.mp hq
      obtain ⟨w1, w2, w3, w4, w5, w6⟩ := wf σ (fun h v hv => h2 h hkN v hv)
      let σ' := (chainSpec caps N).run σ (wIn c k)
      have h1' : ∀ j, k + 1 ≤ j → j < N → σ' j = q j := fun j hj hjN => by
        show (chainSpec caps N).run σ (wIn c k) j = q j
        rw [(w5 j (by omega)).2]; exact h1 j (by omega) hjN
      have h2' : 0 < k + 1 → k + 1 < N → ∀ v, (c (k + 1)).enter = some v →
          (σ' (k + 1 - 1)).head? = some v := by
        intro _ hk1 v hv
        rw [hlink (k + 1) (by omega) hk1] at hv
        simp only [Nat.add_sub_cancel]
        show ((chainSpec caps N).run σ (wIn c k) k).head? = some v
        rw [w3, h1 k (Nat.le_refl _) hkN, hqk]
        simp only [overValues, Nat.add_sub_cancel, hqk] at hv
        split at hv
        · rw [hv]; rfl
        · cases hv
      obtain ⟨i1, i2, i3, i4⟩ := ih (k + 1) (by omega) σ' h1' h2'
      refine ⟨?_, ?_, ?_, ?_⟩
      · intro i hi hiN
        rw [projN_append]
        rcases Nat.lt_or_ge k i with hlt | hge
        · rw [(w5 i hlt).1, i1 i hlt hiN]; rfl
        · have hik : i = k := by omega
          subst hik
          have i2' := i2 (by omega)
          simp only [Nat.add_sub_cancel] at i2'
          rw [w1, i2']
          simp only [hqk]
          cases he : (c i).enter <;> cases hg : (c i).gone <;>
            simp [fifoEvs, overValues, hg, he, Cycle.over]
      · intro hk0
        rw [projN_append, w2 hk0, (projN_below caps N hN (k - 1) _ (k + 1 - 1) σ' i3 (by omega)).1,
          List.append_nil, hlink k hk0 hkN]
        have hd := hnodrop (k - 1) (by omega)
        simp [Cycle.over, hd]
      · exact above_append N w4 (above_mono N (by omega) i3)
      · intro e he
        rcases List.mem_append.mp he with h | h
        · exact w6 e h
        · exact i4 e h
    · -- hop `k` holds a token: its oldest moves on first
      rename_i hq
      have hqk : q k ≠ [] := fun h => hq (List.isEmpty_iff.mpr h)
      have h2' : 0 < k + 1 → k + 1 < N → ∀ v, (c (k + 1)).enter = some v →
          (σ (k + 1 - 1)).head? = some v := by
        intro _ hk1 v hv
        rw [hlink (k + 1) (by omega) hk1] at hv
        simp only [Nat.add_sub_cancel] at hv ⊢
        rw [h1 k (Nat.le_refl _) hkN]
        simp only [overValues] at hv
        split at hv
        · cases hqq : q k with
          | nil => exact absurd hqq hqk
          | cons a t => rw [hqq] at hv; simpa using hv
        · cases hv
      obtain ⟨i1, i2, i3, i4⟩ := ih (k + 1) (by omega) σ (fun j hj hjN => h1 j (by omega) hjN) h2'
      let σ'' := (chainSpec caps N).run σ (chainAux N q c f (k + 1))
      have hfr : ∀ j, j < k → σ'' j = σ j := fun j hj =>
        (projN_below caps N hN j _ (k + 1 - 1) σ i3 (by omega)).2
      obtain ⟨w1, w2, w3, w4, w5, w6⟩ := wf σ'' (fun h v hv => by
        rw [hfr (k - 1) (by omega)]; exact h2 h hkN v hv)
      refine ⟨?_, ?_, ?_, ?_⟩
      · intro i hi hiN
        rw [projN_append]
        rcases Nat.lt_or_ge k i with hlt | hge
        · rw [(w5 i hlt).1, i1 i hlt hiN, List.append_nil]
        · have hik : i = k := by omega
          subst hik
          have i2' := i2 (by omega)
          simp only [Nat.add_sub_cancel] at i2'
          rw [w1, i2']
          cases hqq : q i with
          | nil => exact absurd hqq hqk
          | cons a t =>
            cases he : (c i).enter <;> cases hg : (c i).gone <;>
              simp [fifoEvs, overValues, hg, he, Cycle.over]
      · intro hk0
        rw [projN_append, (projN_below caps N hN (k - 1) _ (k + 1 - 1) σ i3 (by omega)).1,
          List.nil_append, w2 hk0, hlink k hk0 hkN]
        have hd := hnodrop (k - 1) (by omega)
        simp [Cycle.over, hd]
      · exact above_append N (above_mono N (by omega) i3) w4
      · intro e he
        rcases List.mem_append.mp he with h | h
        · exact i4 e h
        · exact w6 e h

end ChainProj

theorem projN_above (caps : Nat → Nat) (N : Nat) (hN : 0 < N) (j : Nat) (hj : N ≤ j) :
    ∀ (u : List (Ev Nat (Option D))) (σ : Nat → List D),
      projN (fun k => fifo D (caps k)) (chainPD N) j σ u = []
  | [], _ => rfl
  | (k, r) :: u, σ => by
    simp only [projN]
    rcases chainPD_cases (D := D) N k hN with ⟨hk, hp⟩ | ⟨hk0, hkN, hp⟩ | ⟨hk, hp⟩ | ⟨hk, hp⟩ |
      ⟨hk, hp⟩ <;> simp only [hp]
    · rw [if_neg (by omega)]; exact projN_above caps N hN j hj u _
    · rw [if_neg (by omega), if_neg (by omega)]; exact projN_above caps N hN j hj u _
    · rw [if_neg (by omega)]; exact projN_above caps N hN j hj u _
    · rw [if_neg (by omega)]; exact projN_above caps N hN j hj u _
    · exact projN_above caps N hN j hj u _

section Unit

variable {M : Model I S O}

/-- Hop `j`'s queue (no hop, an empty queue, when `j ≥ N`). -/
def hopQ (N : Nat) (α : Nat → S → List D) (j : Nat) (s : S) : List D := if j < N then α j s else []

/-- Hop `j`'s events of a cycle (none when `j ≥ N`). -/
def hopE (N : Nat) (α : Nat → S → List D) (ev : Nat → I → S → Cycle D) (j : Nat) (x : I) (s : S) :
    List (Ev Hop (Option D)) :=
  if j < N then hopEvs (α j) (ev j) x s else []

/-- The run of the chain up to cycle `n`: its state is every hop's queue, its events of a cycle
`chainEvs`; every later cycle stutters. -/
def chainExec (M : Model I S O) (N : Nat) (α : Nat → S → List D) (ev : Nat → I → S → Cycle D)
    (i : Nat → I) (s : S) (R n : Nat) : Exec (Nat → List D) Nat (Option D) where
  R0 := R
  arch k := fun j => hopQ N α j (M.after i s (min k n))
  evs k := if k < n then
      chainEvs N (fun j => α j (M.after i s k)) (fun j => ev j (i k) (M.after i s k)) else []

/-- **`N` hops in a row, for a unit.** Each hop `j < N` (capacity `caps j > 0`) meets
`order_run`'s hypotheses; in every cycle the token entering hop `j` (`0 < j`) is the one leaving hop
`j - 1`, and no token is dropped before the last point. Then over cycles `R .. n-1`:
- the unit's run refines the wired product of the hops' queues (`Exec.prodN_refines`), and through
  `chain_refines` one queue of capacity `capSum caps N` (`Exec.map_refines`);
- the values that entered the first hop are those that were over at the last point followed by the
  tokens in the chain (`inside`: the last hop's first), and at most `capSum caps N` are in it. -/
theorem chain_run (caps : Nat → Nat) (N : Nat) (hN : 0 < N) (hcaps : ∀ j, j < N → 0 < caps j)
    (α : Nat → S → List D) (ev : Nat → I → S → Cycle D) {i : Nat → I} {s : S} {R n : Nat}
    (hn : R ≤ n) (h0 : ∀ j, j < N → α j (M.after i s R) = [])
    (hstep : ∀ j, j < N → ∀ k, R ≤ k → k < n →
      α j (M.after i s (k + 1)) = fifoNext (α j (M.after i s k)) (ev j (i k) (M.after i s k)))
    (hok : ∀ j, j < N → ∀ k, R ≤ k → k < n →
      orderOK (α j (M.after i s k)) (ev j (i k) (M.after i s k)) ∧
        capOK (caps j) (α j (M.after i s k)) (ev j (i k) (M.after i s k)))
    (hlink : ∀ j, 0 < j → j < N → ∀ k, R ≤ k → k < n →
      (ev j (i k) (M.after i s k)).enter =
        leaving (α (j - 1) (M.after i s k)) (ev (j - 1) (i k) (M.after i s k)))
    (hnodrop : ∀ j, j + 1 < N → ∀ k, R ≤ k → k < n → (ev j (i k) (M.after i s k)).drop = false) :
    (chainExec M N α ev i s R n).Refines (chainSpec caps N) ∧
      ((chainExec M N α ev i s R n).map (chain_refines caps N hN)).Refines (fifo D (capSum caps N)) ∧
      enteredOf ((fifo D (caps 0)).annot [] (M.evsFrom (hopEvs (α 0) (ev 0)) i s R n)) =
        goneOf ((fifo D (caps (N - 1))).annot [] (M.evsFrom (hopEvs (α (N - 1)) (ev (N - 1))) i s R n)) ++
          inside (fun j => α j (M.after i s n)) N ∧
      (inside (fun j => α j (M.after i s n)) N).length ≤ capSum caps N := by
  -- each hop's window
  have hwin : ∀ j, j < N → M.WindowOK (fifo D (caps j)) (α j) (hopEvs (α j) (ev j)) i s R n ∧
      ∀ k, R ≤ k → k ≤ n → (α j (M.after i s k)).length ≤ caps j := fun j hj =>
    order_window (caps j) (hcaps j hj) (α j) (ev j) (h0 j hj) (hstep j hj) (hok j hj)
  let XS : Nat → Exec (List D) Hop (Option D) := fun j => M.window (hopQ N α j) (hopE N α ev j) i s R n
  have hXS : ∀ j, (XS j).Refines (fifo D (caps j)) := by
    intro j
    apply Model.window_refines
    intro k hk hkn
    by_cases hj : j < N
    · simp only [hopQ, hopE, hj, if_true]
      exact (hwin j hj).1 k hk hkn
    · simp only [hopQ, hopE, hj, if_false]
      exact ⟨trivial, rfl⟩
  have hnoleave : ∀ j, j + 1 < N → ∀ k, R ≤ k → k < n →
      leaving (α j (M.after i s k)) (ev j (i k) (M.after i s k)) =
        overValues (α j (M.after i s k)) (ev j (i k) (M.after i s k)) := by
    intro j hj k hk hkn
    simp [leaving, hnodrop j hj k hk hkn]
  have hcyc : ∀ k, R ≤ k → k < n →
      (∀ j, j < N → projN (fun k => fifo D (caps k)) (chainPD N) j (fun j => hopQ N α j (M.after i s k))
        (chainEvs N (fun j => α j (M.after i s k)) (fun j => ev j (i k) (M.after i s k))) =
          fifoEvs (α j (M.after i s k)) (ev j (i k) (M.after i s k))) ∧
      (∀ e ∈ chainEvs N (fun j => α j (M.after i s k)) (fun j => ev j (i k) (M.after i s k)),
        (chainPD (D := D) N e.1).isSome) := by
    intro k hk hkn
    obtain ⟨p1, -, -, p4⟩ := chain_proj caps N (fun j => α j (M.after i s k))
      (fun j => ev j (i k) (M.after i s k)) hN
      (fun j hj0 hjN => by rw [hlink j hj0 hjN k hk hkn, hnoleave (j - 1) (by omega) k hk hkn])
      (fun j hj => hnodrop j hj k hk hkn) N 0 (by omega) (fun j => hopQ N α j (M.after i s k))
      (fun j _ hjN => by simp [hopQ, hjN]) (fun h => absurd h (Nat.lt_irrefl 0))
    exact ⟨fun j hjN => p1 j (Nat.zero_le _) hjN, p4⟩
  have hX : (chainExec M N α ev i s R n).Refines (chainSpec caps N) := by
    apply Exec.prodN_refines (chainPD_wf N) hXS (fun _ => rfl)
    · intro k _ j; rfl
    · intro k hk e he
      simp only [chainExec] at he
      split at he
      · exact (hcyc k hk (by assumption)).2 e he
      · simp at he
    · intro k hk j
      simp only [chainExec, XS, Model.window]
      split
      · rename_i hkn
        rw [Nat.min_eq_left (Nat.le_of_lt hkn)]
        by_cases hj : j < N
        · rw [(hcyc k hk hkn).1 j hj]
          simp [hopE, hj, hopEvs]
        · rw [projN_above caps N hN j (by omega)]
          simp [hopE, hj]
      · rfl
  refine ⟨hX, ?_, ?_, ?_⟩
  · apply Exec.map_refines (chain_refines caps N hN) hX
    intro j hj
    simp only [chainExec, Nat.min_eq_left hn, hopQ, hj, if_true, h0 j hj]
    exact Nat.zero_le _
  · -- each hop's law and the links, hop by hop
    have law : ∀ j, j < N →
        enteredOf ((fifo D (caps j)).annot [] (M.evsFrom (hopEvs (α j) (ev j)) i s R n)) =
          goneOf ((fifo D (caps j)).annot [] (M.evsFrom (hopEvs (α j) (ev j)) i s R n)) ++
            α j (M.after i s n) := fun j hj =>
      (order_run (caps j) (hcaps j hj) (α j) (ev j) hn (h0 j hj) (hstep j hj) (hok j hj)).1
    have link : ∀ j, j + 1 < N →
        goneOf ((fifo D (caps j)).annot [] (M.evsFrom (hopEvs (α j) (ev j)) i s R n)) =
          enteredOf ((fifo D (caps (j + 1))).annot [] (M.evsFrom (hopEvs (α (j + 1)) (ev (j + 1))) i s R n)) := by
      intro j hj
      rw [gone_left (caps j) (hcaps j (by omega)) (α j) (ev j) hn (h0 j (by omega)) (hstep j (by omega))
        (hok j (by omega)) (hnodrop j hj)]
      have annA := Model.annot_window (hwin j (by omega)).1 n hn (Nat.le_refl _)
      have annB := Model.annot_window (hwin (j + 1) hj).1 n hn (Nat.le_refl _)
      rw [h0 j (by omega)] at annA
      rw [h0 (j + 1) hj] at annB
      rw [annA, annB, Model.map_catFrom leftOf rfl (leftOf_append (D := D)),
        Model.map_catFrom enteredOf rfl (enteredOf_append (D := D))]
      apply Model.catFrom_congr
      intro k hk hkn
      simp only [hopEvs, leftOf_cycle, enteredOf_cycle]
      rw [hlink (j + 1) (by omega) hj k hk hkn]
      rfl
    have key : ∀ m, m < N →
        enteredOf ((fifo D (caps 0)).annot [] (M.evsFrom (hopEvs (α 0) (ev 0)) i s R n)) =
          goneOf ((fifo D (caps m)).annot [] (M.evsFrom (hopEvs (α m) (ev m)) i s R n)) ++
            inside (fun j => α j (M.after i s n)) (m + 1) := by
      intro m
      induction m with
      | zero => intro h; rw [law 0 h]; simp [inside]
      | succ m ih =>
        intro h
        rw [ih (by omega), link m h, law (m + 1) h]
        simp [inside, List.append_assoc]
    have := key (N - 1) (by omega)
    rwa [show N - 1 + 1 = N by omega] at this
  · exact inside_length_le caps _ N (fun j hj => (hwin j hj).2 n hn (Nat.le_refl _))

end Unit

end Pyrope.Hops
