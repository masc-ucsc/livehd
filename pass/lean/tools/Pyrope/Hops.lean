import Pyrope.Token

/-!
# Two hops in a row

A rule belongs to one hop, so one token can cross hops of different rules (Pyrope's page: "A rule
belongs to one hop"). A token that moves on from point `p` enters the next hop in the same cycle
(the goals mode's `enter` of a hop is `leaves` of the point before it). This file composes the
meaning of two hops `A` (to point `p`) and `B` (from `p` on), each `order`, `one` or `stage`.

- `chain_sublist`: what moved on from `B` is a sublist of what entered `A` (in order, none twice),
  from the two hops' conservation and the link "what moved on from `A` entered `B`".
- `chain_conserve`: when nothing is dropped at `p`, the two hops are one queue: what entered `A` is
  what was over at `B`'s point, followed by `B`'s queue, followed by `A`'s queue.
- `two_run`: the same for a unit, from the two hops' readings (`order_run`'s hypotheses for each
  hop) and the link per cycle: the token entering `B` is the one leaving `A` (`leaving`).
  With `cap_A` and `cap_B` the hops' capacities, at most `cap_A + cap_B` tokens are between `A`'s
  first point and `B`'s point.

Pure Lean (no Mathlib, no hardware).
-/

namespace Pyrope.Hops

open HDLProof.Theory Pyrope.Token

variable {D : Type}

/-- **Two hops: what moved on from the second is a sublist of what entered the first.** -/
theorem chain_sublist {eA gA lA eB gB lB qA qB : List D} (hA : eA = gA ++ qA)
    (hlA : List.Sublist lA gA) (hlink : lA = eB) (hB : eB = gB ++ qB) (hlB : List.Sublist lB gB) :
    List.Sublist lB eA := by
  have h1 : List.Sublist lB eB := hB ▸ hlB.trans (List.sublist_append_left _ _)
  have h2 : List.Sublist eB eA := hlink ▸ hA ▸ hlA.trans (List.sublist_append_left _ _)
  exact h1.trans h2

/-- **Two hops with no drop between them are one queue**, the second hop's tokens the older. -/
theorem chain_conserve {eA gA qA eB gB qB : List D} (hA : eA = gA ++ qA) (hlink : gA = eB)
    (hB : eB = gB ++ qB) : eA = gB ++ (qB ++ qA) := by
  rw [hA, hlink, hB, List.append_assoc]

section Unit

variable {I S O : Type} {M : Model I S O}

/-- **What two hops in a row mean for a unit.** Hops `A` (capacity `ca`) and `B` (capacity `cb`)
each meet `order_run`'s hypotheses, and in every cycle the token entering `B` is the one leaving
`A`. Then over cycles `R .. n-1` the values that moved on from `B`'s point are a sublist of those
that entered `A` (in order, none twice); when nothing is dropped at `A`'s point, the values that
entered `A` are those that were over at `B`'s point followed by `B`'s queue and `A`'s queue, and at
most `ca + cb` tokens are inside. -/
theorem two_run (ca cb : Nat) (hca : 0 < ca) (hcb : 0 < cb) (αA αB : S → List D)
    (evA evB : I → S → Cycle D) {i : Nat → I} {s : S} {R n : Nat} (hn : R ≤ n)
    (hA0 : αA (M.after i s R) = []) (hB0 : αB (M.after i s R) = [])
    (hstepA : ∀ k, R ≤ k → k < n →
      αA (M.after i s (k + 1)) = fifoNext (αA (M.after i s k)) (evA (i k) (M.after i s k)))
    (hokA : ∀ k, R ≤ k → k < n →
      orderOK (αA (M.after i s k)) (evA (i k) (M.after i s k)) ∧
        capOK ca (αA (M.after i s k)) (evA (i k) (M.after i s k)))
    (hstepB : ∀ k, R ≤ k → k < n →
      αB (M.after i s (k + 1)) = fifoNext (αB (M.after i s k)) (evB (i k) (M.after i s k)))
    (hokB : ∀ k, R ≤ k → k < n →
      orderOK (αB (M.after i s k)) (evB (i k) (M.after i s k)) ∧
        capOK cb (αB (M.after i s k)) (evB (i k) (M.after i s k)))
    (hlink : ∀ k, R ≤ k → k < n →
      (evB (i k) (M.after i s k)).enter = leaving (αA (M.after i s k)) (evA (i k) (M.after i s k))) :
    List.Sublist (leftOf ((fifo D cb).annot [] (M.evsFrom (hopEvs αB evB) i s R n)))
        (enteredOf ((fifo D ca).annot [] (M.evsFrom (hopEvs αA evA) i s R n))) ∧
      ((∀ k, R ≤ k → k < n → (evA (i k) (M.after i s k)).drop = false) →
        enteredOf ((fifo D ca).annot [] (M.evsFrom (hopEvs αA evA) i s R n)) =
          goneOf ((fifo D cb).annot [] (M.evsFrom (hopEvs αB evB) i s R n)) ++
            (αB (M.after i s n) ++ αA (M.after i s n)) ∧
        (αB (M.after i s n) ++ αA (M.after i s n)).length ≤ ca + cb) := by
  obtain ⟨eqA, lenA⟩ := order_run ca hca αA evA hn hA0 hstepA hokA
  obtain ⟨eqB, lenB⟩ := order_run cb hcb αB evB hn hB0 hstepB hokB
  obtain ⟨winA, -⟩ := order_window ca hca αA evA hA0 hstepA hokA
  obtain ⟨winB, -⟩ := order_window cb hcb αB evB hB0 hstepB hokB
  have annA := Model.annot_window winA n hn (Nat.le_refl _)
  have annB := Model.annot_window winB n hn (Nat.le_refl _)
  rw [hA0] at annA
  rw [hB0] at annB
  -- what moved on from `A` entered `B`
  have hlink' : leftOf ((fifo D ca).annot [] (M.evsFrom (hopEvs αA evA) i s R n)) =
      enteredOf ((fifo D cb).annot [] (M.evsFrom (hopEvs αB evB) i s R n)) := by
    rw [annA, annB, Model.map_catFrom leftOf rfl (leftOf_append (D := D)),
      Model.map_catFrom enteredOf rfl (enteredOf_append (D := D))]
    apply Model.catFrom_congr
    intro k hk hkn
    simp only [hopEvs, leftOf_cycle, enteredOf_cycle, hlink k hk hkn]
  refine ⟨chain_sublist eqA (left_sublist_gone _) hlink' eqB (left_sublist_gone _), ?_⟩
  intro hnodrop
  have hgl := gone_left ca hca αA evA hn hA0 hstepA hokA hnodrop
  refine ⟨chain_conserve eqA (hgl.trans hlink') eqB, ?_⟩
  rw [List.length_append]
  omega

end Unit

end Pyrope.Hops
