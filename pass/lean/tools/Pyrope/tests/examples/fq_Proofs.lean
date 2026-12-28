/-
The goals of `fq` (the two-item queue of `ff` with a flush; token `items` with rule `order`, `max=2`,
`kill=flush`), closed by an inductive invariant; then what `kill` means (`Pyrope.Points.kill_left_sublist`):
the items that left `deq` are a sublist of those that entered (in order, none twice; the flushed ones
gone).
-/
import fq_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Points

open fq_Lgraph Pyrope.Bits Pyrope.Token Pyrope.Points

namespace FqProof

def M : Pyrope.Model fq_in fq_state fq_out := ⟨fq_next, fq_comb⟩

/-- The queue holds `n` items, and the ghost queue of `items` (its length `st_flop_20`, its entries
`st_flop_24`, `st_flop_28`) holds the same ones; the ghost's ages (`st_flop_16`, `st_flop_32`,
`st_flop_36`) play no part. -/
def Inv (s : fq_state) : Prop :=
  s.st_flop_20 = s.st_n ∧ s.st_n ≠ 3#2 ∧ (s.st_n ≠ 0#2 → s.st_flop_24 = s.st_e0) ∧
    (s.st_n = 2#2 → s.st_flop_28 = s.st_e1)

theorem init (x : fq_in) (s : fq_state) (hr : x.in_reset = 1#1) : Inv (fq_next x s) := by
  obtain ⟨clk, flush, offer, rst, take, xx⟩ := x
  simp only at hr
  subst hr
  simp [Inv, fq_next, flop_next, bitvec_nonzero]

theorem step (x : fq_in) (s : fq_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (fq_next x s) := by
  obtain ⟨clk, flush, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, f28, f32, f36, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, h2, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv1_cases flush with rfl | rfl <;> rcases bv2_cases f20 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [Inv, fq_next, flop_next, bool_to_bv1, bitvec_nonzero]
      at h2 h3 h4 ⊢ <;>
    simp_all

theorem bits (x : fq_in) (s : fq_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (fq_comb x s).out_goal0 = 1 ∧ (fq_comb x s).out_goal1 = 1 ∧ (fq_comb x s).out_goal2 = 1 := by
  obtain ⟨clk, flush, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, f28, f32, f36, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, h2, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv1_cases flush with rfl | rfl <;> rcases bv2_cases f20 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [fq_comb, bool_to_bv1, bitvec_nonzero] at h2 h3 h4 ⊢ <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : fq_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (fq_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

theorem inv_at {i : Nat → fq_in} {s : fq_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## What `kill` means for `fq` -/

/-- The ghost queue of `items`, oldest first. -/
def αQ (s : fq_state) : List (BitVec 4) :=
  if s.st_flop_20 = 0#2 then [] else if s.st_flop_20 = 1#2 then [s.st_flop_24]
  else [s.st_flop_24, s.st_flop_28]

/-- The cycle at `deq`: an item enters when offered with space and no flush; the item at the head is
over when taken or flushed, and dropped when flushed. -/
def ev (x : fq_in) (s : fq_state) : Cycle (BitVec 4) where
  enter := if x.in_offer = 1#1 ∧ s.st_n ≠ 2#2 ∧ x.in_flush = 0#1 then some x.in_x else none
  offered := decide (x.in_offer = 1#1 ∧ x.in_flush = 0#1)
  valid := decide (s.st_n ≠ 0#2)
  gone := decide (s.st_n ≠ 0#2 ∧ (x.in_take = 1#1 ∨ x.in_flush = 1#1))
  drop := decide (x.in_flush = 1#1)

/-- The flush kills every item in the queue. -/
def kill (x : fq_in) (_ : fq_state) (_ : BitVec 4) : Bool := decide (x.in_flush = 1#1)

theorem cycle (x : fq_in) (s : fq_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    αQ (fq_next x s) = killNext (kill x s) (αQ s) (ev x s) := by
  obtain ⟨clk, flush, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, f28, f32, f36, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, h2, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv1_cases flush with rfl | rfl <;> rcases bv2_cases f20 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [αQ, ev, kill, killNext, fq_next, flop_next, bool_to_bv1,
      bitvec_nonzero] at h2 h3 h4 ⊢ <;>
    simp_all

/-- **What `kill` means for `fq`**: on every run from reset, the items that left `deq` are a sublist
of those that entered: in order, none twice, the flushed ones gone. -/
theorem flushed {i : Nat → fq_in} {s : fq_state} {n R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1)
    (hn : R ≤ n) :
    List.Sublist (M.catFrom (fun x s => (leaving (αQ s) (ev x s)).toList) i s R n)
      (M.catFrom (fun x s => (ev x s).enter.toList) i s R n) := by
  have h0 : αQ (M.after i s R) = [] := by
    have : (M.after i s R).st_flop_20 = 0#2 :=
      M.at_reset (fun x => x.in_reset = 1#1) (fun s => s.st_flop_20 = 0#2) hR i s hon
        fun x s hx => by simp [M, fq_next, flop_next, bitvec_nonzero, hx]
    simp [αQ, this]
  exact kill_left_sublist kill αQ ev hn h0
    (fun k hk _ => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk))

end FqProof

open FqProof in
theorem «fq».«token».«items».«order» : Goals.«fq».«token».«items».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open FqProof in
theorem «fq».«token».«items».«capacity» : Goals.«fq».«token».«items».«capacity» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open FqProof in
theorem «fq».«ensures».«order» : Goals.«fq».«ensures».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2)
