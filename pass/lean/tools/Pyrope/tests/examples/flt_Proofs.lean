/-
The goals of `flt` (token `t`, `order` hops `i → k → o`, with `when=d != 0` at `o`), closed by an
inductive invariant; then what `when` means (`Pyrope.Points.when_run`): the tokens that left `o`
are a sublist of those that left `k`. The unit has no claim per token, so its ghost keeps counts
only and the tokens are compared by number (`Unit` values).
-/
import flt_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Points

open flt_Lgraph Pyrope.Bits Pyrope.Token Pyrope.Points

namespace FltProof

def M : Pyrope.Model flt_in flt_state flt_out := ⟨flt_next, flt_comb⟩

/-- Hop `i → k` holds the token of the stage (`st_flop_16`); hop `k → o` holds none: a token that
enters it is taken at once (`st_flop_20`). -/
def Inv (s : flt_state) : Prop :=
  s.st_flop_16 = (if s.st_v = 1#1 then 1#2 else 0#2) ∧ s.st_flop_20 = 0#2

theorem init (x : flt_in) (s : flt_state) (hr : x.in_reset = 1#1) : Inv (flt_next x s) := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  simp only at hr
  subst hr
  simp [Inv, flt_next, flop_next, bitvec_nonzero]

theorem step (x : flt_in) (s : flt_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (flt_next x s) := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  obtain ⟨f16, f20, v, d⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h2
  by_cases hd : d = 0#8 <;> have hd' : (0#8 = d) = (d = 0#8) := propext ⟨Eq.symm, Eq.symm⟩ <;>
  rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases ordy with rfl | rfl <;>
    rcases bv1_cases v with rfl | rfl <;>
    simp (config := { decide := true }) at h1 <;> subst h1 <;>
    simp (config := { decide := true }) [Inv, flt_next, flop_next, bool_to_bv1, bitvec_nonzero, hd, hd'] <;>
    simp_all

theorem bits (x : flt_in) (s : flt_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (flt_comb x s).out_goal0 = 1 ∧ (flt_comb x s).out_goal1 = 1 ∧ (flt_comb x s).out_goal2 = 1 ∧
      (flt_comb x s).out_goal3 = 1 := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  obtain ⟨f16, f20, v, d⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h2
  by_cases hd : d = 0#8 <;> have hd' : (0#8 = d) = (d = 0#8) := propext ⟨Eq.symm, Eq.symm⟩ <;>
  rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases ordy with rfl | rfl <;>
    rcases bv1_cases v with rfl | rfl <;>
    simp (config := { decide := true }) at h1 <;> subst h1 <;>
    simp (config := { decide := true }) [flt_comb, bool_to_bv1, bitvec_nonzero, hd, hd'] <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : flt_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (flt_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

theorem inv_at {i : Nat → flt_in} {s : flt_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## What `when` means for `flt` -/

/-- The ghost of hop `i → k` (its count `st_flop_16`). -/
def αK (s : flt_state) : List Unit := if s.st_flop_16 = 0#2 then [] else [()]
/-- The ghost of hop `k → o` (`st_flop_20`). -/
def αO (s : flt_state) : List Unit := if s.st_flop_20 = 0#2 then [] else [()]

/-- The cycle at `k`: a token enters when `i` hands one over; the token at `k` moves on unless `o`
holds it (a nonzero token that the receiver does not take). -/
def evK (x : flt_in) (s : flt_state) : Cycle Unit where
  enter := if x.in_iv = 1#1 ∧ (s.st_v = 0#1 ∨ s.st_d = 0#8 ∨ x.in_ordy = 1#1) then some () else none
  offered := decide (x.in_iv = 1#1)
  valid := decide (s.st_v = 1#1)
  gone := decide (s.st_v = 1#1 ∧ (s.st_d = 0#8 ∨ x.in_ordy = 1#1))
  drop := false

/-- The condition of `o`'s `when`, on the token at `k`. -/
def w (_ : flt_in) (s : flt_state) : Bool := decide (s.st_d ≠ 0#8)

/-- The cycle at `o`: the token that leaves `k` enters when its data is nonzero, and is taken at once. -/
def evO (x : flt_in) (s : flt_state) : Cycle Unit where
  enter := if w x s then leaving (αK s) (evK x s) else none
  offered := decide (s.st_v = 1#1 ∧ s.st_d ≠ 0#8)
  valid := decide (s.st_v = 1#1 ∧ s.st_d ≠ 0#8)
  gone := decide (s.st_v = 1#1 ∧ s.st_d ≠ 0#8 ∧ x.in_ordy = 1#1)
  drop := false

theorem cycle (x : flt_in) (s : flt_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    αO (flt_next x s) = fifoNext (αO s) (evO x s) ∧ orderOK (αO s) (evO x s) ∧
      capOK 2 (αO s) (evO x s) := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  obtain ⟨f16, f20, v, d⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h2
  by_cases hd : d = 0#8 <;> have hd' : (0#8 = d) = (d = 0#8) := propext ⟨Eq.symm, Eq.symm⟩ <;>
  rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases ordy with rfl | rfl <;>
    rcases bv1_cases v with rfl | rfl <;>
    simp (config := { decide := true }) at h1 <;> subst h1 <;>
    simp (config := { decide := true }) [αO, αK, evO, evK, w, leaving, overValues, fifoNext, orderOK,
      capOK, flt_next, flop_next, bool_to_bv1, bitvec_nonzero, hd, hd'] <;>
    simp_all

/-- **What `when` means for `flt`**: on every run from reset, the tokens that left `o` are a sublist
of those that left `k` (the ones with data zero stop inside). -/
theorem filtered {i : Nat → flt_in} {s : flt_state} {n R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1)
    (hn : R ≤ n) :
    List.Sublist (leftOf ((fifo Unit 2).annot [] (M.evsFrom (hopEvs αO evO) i s R n)))
      (M.catFrom (fun x s => (leaving (αK s) (evK x s)).toList) i s R n) := by
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk)
  have h0 : αO (M.after i s R) = [] := by
    have : (M.after i s R).st_flop_20 = 0#2 :=
      M.at_reset (fun x => x.in_reset = 1#1) (fun s => s.st_flop_20 = 0#2) hR i s hon
        fun x s hx => by simp [M, flt_next, flop_next, bitvec_nonzero, hx]
    simp [αO, this]
  exact when_run 2 (by decide) w (fun x s => leaving (αK s) (evK x s)) αO evO hn h0
    (fun k hk _ => (hc k hk).1) (fun k hk _ => (hc k hk).2) (fun _ _ _ => rfl)

end FltProof

open FltProof in
theorem «flt».«token».«t».«order».«k» : Goals.«flt».«token».«t».«order».«k» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open FltProof in
theorem «flt».«token».«t».«capacity».«k» : Goals.«flt».«token».«t».«capacity».«k» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open FltProof in
theorem «flt».«token».«t».«order».«o» : Goals.«flt».«token».«t».«order».«o» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.1)

open FltProof in
theorem «flt».«token».«t».«capacity».«o» : Goals.«flt».«token».«t».«capacity».«o» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2)
