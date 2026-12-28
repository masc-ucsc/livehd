/-
The goals of `bur` (one token at a time, handed over in a burst of two beats: `beats=two` at `o`),
closed by an inductive invariant; then what `beats` means (`Pyrope.Points.beats_run`,
`beats_consecutive`): from the cycle a burst starts, the token is over exactly at its second taken
beat, and no other token moves on in between.
-/
import bur_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Points

open bur_Lgraph Pyrope.Bits Pyrope.Points

namespace BurProof

def M : Pyrope.Model bur_in bur_state bur_out := ⟨bur_next, bur_comb⟩

/-- The hop holds the stage's token (`st_flop_16`, its value `st_flop_20`); the beats still to come
(`st_flop_132`) are one after the first beat (`b`) and none otherwise. -/
def Inv (s : bur_state) : Prop :=
  s.st_flop_16 = s.st_v ∧ (s.st_v = 1#1 → s.st_flop_20 = s.st_d) ∧
    s.st_flop_132 = (if s.st_b = 1#1 then 1#2 else 0#2) ∧ (s.st_b = 1#1 → s.st_v = 1#1)

theorem init (x : bur_in) (s : bur_state) (hr : x.in_reset = 1#1) : Inv (bur_next x s) := by
  obtain ⟨a, clk, go, rst, take⟩ := x
  simp only at hr
  subst hr
  simp [Inv, bur_next, flop_next, bitvec_nonzero]

theorem step (x : bur_in) (s : bur_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (bur_next x s) := by
  obtain ⟨a, clk, go, rst, take⟩ := x
  obtain ⟨f16, f20, v, d, b, f132⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv1_cases f16 with rfl | rfl <;> rcases bv1_cases b with rfl | rfl <;>
    simp (config := { decide := true }) at h3 <;> subst h3 <;>
    simp (config := { decide := true }) [Inv, bur_next, flop_next, bool_to_bv1, bitvec_nonzero]
      at h2 h4 ⊢ <;>
    simp_all

theorem bits (x : bur_in) (s : bur_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (bur_comb x s).out_goal0 = 1 ∧ (bur_comb x s).out_goal1 = 1 ∧ (bur_comb x s).out_goal2 = 1 := by
  obtain ⟨a, clk, go, rst, take⟩ := x
  obtain ⟨f16, f20, v, d, b, f132⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv1_cases f16 with rfl | rfl <;> rcases bv1_cases b with rfl | rfl <;>
    simp (config := { decide := true }) at h3 <;> subst h3 <;>
    simp (config := { decide := true }) [bur_comb, bool_to_bv1, bitvec_nonzero] at h2 h4 ⊢ <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : bur_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (bur_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

theorem inv_at {i : Nat → bur_in} {s : bur_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## What `beats` means for `bur` -/

/-- The beats still to come of the token at `o` (the ghost `st_flop_132`). -/
def left (s : bur_state) : Nat := s.st_flop_132.toNat

/-- The cycle at `o`: a beat is taken when the token is presented and the receiver takes; a token
has two beats. -/
def bc (x : bur_in) (s : bur_state) : BeatCycle where
  takes := decide (s.st_v = 1#1 ∧ x.in_take = 1#1)
  beats := 2

theorem cycle (x : bur_in) (s : bur_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    left (bur_next x s) = beatNext (left s) (bc x s) := by
  obtain ⟨a, clk, go, rst, take⟩ := x
  obtain ⟨f16, f20, v, d, b, f132⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv1_cases f16 with rfl | rfl <;> rcases bv1_cases b with rfl | rfl <;>
    simp (config := { decide := true }) at h3 <;> subst h3 <;>
    simp (config := { decide := true }) [left, bc, beatNext, bur_next, flop_next, bool_to_bv1,
      bitvec_nonzero] at h2 h4 ⊢ <;>
    simp_all

/-- **A burst of `bur` is over at its second taken beat**: on every run from reset, from a cycle
`k0` where a token's first beat is taken, while the token is not over its beats left plus its beats
taken are two (so it is over at the second), and no other token moves on meanwhile. -/
theorem burst {i : Nat → bur_in} {s : bur_state} {R k0 : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1)
    (hk0 : R ≤ k0) (hstart : beatLeaves (left (M.after i s k0)) (bc (i k0) (M.after i s k0)) = true) :
    ∀ L, 0 < L →
      (∀ j, j < L → beatGone (left (M.after i s (k0 + j))) (bc (i (k0 + j)) (M.after i s (k0 + j))) = false) →
      left (M.after i s (k0 + L)) +
          Pyrope.Progress.countFrom (fun m => (bc (i m) (M.after i s m)).takes) k0 L = 2 ∧
        beatLeaves (left (M.after i s (k0 + L))) (bc (i (k0 + L)) (M.after i s (k0 + L))) = false := by
  intro L hL hng
  obtain ⟨h1, h2⟩ := beats_run (M := M) (N := 2) left bc
    (fun k hk => cycle (i k) (M.after i s k) (hoff k (by omega)) (inv_at hR hon hoff k (by omega)))
    hstart rfl (by decide) L hL hng
  exact ⟨h1, beats_consecutive _ _ (by omega)⟩

end BurProof

open BurProof in
theorem «bur».«token».«t».«order» : Goals.«bur».«token».«t».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open BurProof in
theorem «bur».«token».«t».«one» : Goals.«bur».«token».«t».«one» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open BurProof in
theorem «bur».«ensures».«payload» : Goals.«bur».«ensures».«payload» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2)
