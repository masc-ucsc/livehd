/-
The goals of `two` (two elastic stages; token `t` with rule `order` and no `max`, so the goals mode
counts the tokens that entered and left, `Pyrope.Tracker`), closed by an invariant over the two
32-bit counters. The unit has no claim per token, so the counters' law is all `order` says here
(`Tracker.queue_law` with no relation: no more left than entered).
-/
import two_Goals
import Pyrope.Model
import Pyrope.Bits
import LeanSemanticPrimitives.Translation.OpSpec
open two_Lgraph Pyrope.Bits

namespace TwoProof

def M : Pyrope.Model two_in two_state two_out := ⟨two_next, two_comb⟩

/-- The model's 32-bit wrap of a 33-bit value. -/
theorem low32 (y : BitVec 33) : (sem_get_mask y (4294967295#33) : BitVec 32) = y.setWidth 32 := by
  apply BitVec.eq_of_getLsbD_eq
  intro j hj
  have hm : ∀ i, (4294967295#33).getLsbD i = (decide (0 ≤ i) && decide (i < 0 + 32)) := by
    intro i
    rw [show (4294967295#33) = BitVec.ofNat 33 (2 ^ 32 - 1) from rfl, BitVec.getLsbD_ofNat,
      Nat.testBit_two_pow_sub_one]
    by_cases h : i < 32
    · simp [h]; omega
    · simp [h]
  rw [OpSpec.sem_get_mask_getLsbD, OpSpec.mask_indices_range _ hm, OpSpec.range'_getElem?,
    BitVec.getLsbD_setWidth]
  simp [hj]

/-- The ghost counters of `t` (entered `st_flop_16`, left `st_flop_20`) differ by the tokens the two
stages hold. -/
def Inv (s : two_state) : Prop :=
  s.st_flop_16 - s.st_flop_20 =
    (if s.st_v1 = 1#1 then 1#32 else 0#32) + (if s.st_v2 = 1#1 then 1#32 else 0#32)

theorem init (x : two_in) (s : two_state) (hr : x.in_reset = 1#1) : Inv (two_next x s) := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  simp only at hr
  subst hr
  simp [Inv, two_next, flop_next, bitvec_nonzero]

theorem step (x : two_in) (s : two_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (two_next x s) := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  obtain ⟨acc, del, k, v1, d1, v2, d2⟩ := s
  unfold Inv at h
  simp only at hr h
  subst hr
  rcases bv1_cases v1 with rfl | rfl <;> rcases bv1_cases v2 with rfl | rfl <;>
    rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases ordy with rfl | rfl <;>
    simp (config := { decide := true }) [Inv, two_next, flop_next, bool_to_bv1, bitvec_nonzero, low32]
      at h ⊢ <;>
    (try simp only [bv_zext] at *) <;> bv_omega

theorem bits (x : two_in) (s : two_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (two_comb x s).out_goal0 = 1 ∧ (two_comb x s).out_goal1 = 1 := by
  obtain ⟨clk, id, iv, ordy, rst⟩ := x
  obtain ⟨acc, del, k, v1, d1, v2, d2⟩ := s
  unfold Inv at h
  simp only at hr h
  subst hr
  rcases bv1_cases v1 with rfl | rfl <;> rcases bv1_cases v2 with rfl | rfl <;>
    rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases ordy with rfl | rfl <;>
    simp (config := { decide := true }) [two_comb, bool_to_bv1, bitvec_nonzero, low32] at h ⊢ <;>
    (try simp only [bv_zext] at *) <;> bv_omega

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : two_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (two_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

end TwoProof

open TwoProof in
theorem «two».«token».«t».«order» : Goals.«two».«token».«t».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open TwoProof in
theorem «two».«token».«t».«capacity» : Goals.«two».«token».«t».«capacity» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2)
