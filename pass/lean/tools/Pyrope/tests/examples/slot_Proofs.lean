/-
The goals of `slot` (a `one` hop: a token offered with `push` is at `resp` the next cycle), closed
by an inductive invariant through `Pyrope.Model.goal_of_reset_inv`.
-/
import slot_Goals
import Pyrope.Model
import Pyrope.Bits

open slot_Lgraph Pyrope.Bits

namespace SlotProof

def M : Pyrope.Model slot_in slot_state slot_out := ⟨slot_next, slot_comb⟩

/-- The ghost queue of `tx` (its length `st_flop_16`, its entry `st_flop_20`) is the slot. -/
def Inv (s : slot_state) : Prop :=
  s.st_flop_16 = s.st_full ∧ (s.st_full = 1#1 → s.st_flop_20 = s.st_q)

theorem init (x : slot_in) (s : slot_state) (hr : x.in_reset = 1#1) : Inv (slot_next x s) := by
  obtain ⟨clk, push, rst, xx⟩ := x
  simp only at hr
  subst hr
  simp [Inv, slot_next, flop_next, bitvec_nonzero]

theorem step (x : slot_in) (s : slot_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    Inv (slot_next x s) := by
  obtain ⟨clk, push, rst, xx⟩ := x
  obtain ⟨f16, f20, q, full⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases push with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    simp (config := { decide := true }) [Inv, slot_next, flop_next, bool_to_bv1, bitvec_nonzero]
      at h2 ⊢ <;>
    simp_all

theorem bits (x : slot_in) (s : slot_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (slot_comb x s).out_goal0 = 1 ∧ (slot_comb x s).out_goal1 = 1 ∧ (slot_comb x s).out_goal2 = 1 := by
  obtain ⟨clk, push, rst, xx⟩ := x
  obtain ⟨f16, f20, q, full⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases push with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    simp (config := { decide := true }) [slot_comb, bool_to_bv1, bitvec_nonzero] at h2 ⊢ <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : slot_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (slot_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

end SlotProof

open SlotProof in
theorem «slot».«token».«tx».«order» : Goals.«slot».«token».«tx».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open SlotProof in
theorem «slot».«token».«tx».«one» : Goals.«slot».«token».«tx».«one» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open SlotProof in
theorem «slot».«ensures».«last» : Goals.«slot».«ensures».«last» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2)
