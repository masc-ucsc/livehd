/-
The goals of `ff` (a two-item queue; token `items` with rule `order`, `max=2`), closed by an
inductive invariant; then what `order` means for it (`Pyrope.Token.order_run`: items leave in the
order they entered) and progress at its head (`Pyrope.Progress.eventually`).
-/
import ff_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Token
import Pyrope.Progress

open ff_Lgraph Pyrope.Bits Pyrope.Token

namespace FfProof

def M : Pyrope.Model ff_in ff_state ff_out := ⟨ff_next, ff_comb⟩

/-- The queue holds `n` items, and the ghost queue of `items` (its length `st_flop_16`, its entries
`st_flop_20`, `st_flop_24`) holds the same ones. -/
def Inv (s : ff_state) : Prop :=
  s.st_flop_16 = s.st_n ∧ s.st_n ≠ 3#2 ∧ (s.st_n ≠ 0#2 → s.st_flop_20 = s.st_e0) ∧
    (s.st_n = 2#2 → s.st_flop_24 = s.st_e1)

theorem init (x : ff_in) (s : ff_state) (hr : x.in_reset = 1#1) : Inv (ff_next x s) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  simp only at hr
  subst hr
  simp [Inv, ff_next, flop_next, bitvec_nonzero]

theorem step (x : ff_in) (s : ff_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (ff_next x s) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, h2, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv2_cases f16 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [Inv, ff_next, flop_next, bool_to_bv1, bitvec_nonzero]
      at h2 h3 h4 ⊢ <;>
    simp_all

theorem bits (x : ff_in) (s : ff_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (ff_comb x s).out_goal0 = 1 ∧ (ff_comb x s).out_goal1 = 1 ∧ (ff_comb x s).out_goal2 = 1 ∧
      (ff_comb x s).out_goal3 = 1 := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, h2, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv2_cases f16 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [ff_comb, bool_to_bv1, bitvec_nonzero] at h2 h3 h4 ⊢ <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : ff_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (ff_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

/-- The invariant at every cycle after a reset of `R` cycles. -/
theorem inv_at {i : Nat → ff_in} {s : ff_state} {R : Nat} (hR : 0 < R) (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## What `order` means for `ff` -/

/-- The ghost queue of `items`, oldest first. -/
def αQ (s : ff_state) : List (BitVec 4) :=
  if s.st_flop_16 = 0#2 then [] else if s.st_flop_16 = 1#2 then [s.st_flop_20]
  else [s.st_flop_20, s.st_flop_24]

/-- The cycle at `deq`: `enq` hands `x` over when offered with space; `deq` presents an item while
the queue holds one, and the item leaves when taken. -/
def ev (x : ff_in) (s : ff_state) : Cycle (BitVec 4) where
  enter := if x.in_offer = 1#1 ∧ s.st_n ≠ 2#2 then some x.in_x else none
  offered := decide (x.in_offer = 1#1)
  valid := decide (s.st_n ≠ 0#2)
  gone := decide (x.in_take = 1#1 ∧ s.st_n ≠ 0#2)
  drop := false

theorem cycle (x : ff_in) (s : ff_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    αQ (ff_next x s) = fifoNext (αQ s) (ev x s) ∧ orderOK (αQ s) (ev x s) ∧ capOK 2 (αQ s) (ev x s) := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, h2, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1
  rcases bv1_cases offer with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    rcases bv2_cases f16 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [αQ, ev, fifoNext, orderOK, capOK, ff_next, flop_next,
      bool_to_bv1, bitvec_nonzero] at h2 h3 h4 ⊢ <;>
    simp_all

/-- **`ff` delivers its items in order**: on every run from reset, the items that left are a prefix
of those that entered (none lost, none twice), and at most two are inside. -/
theorem in_order {i : Nat → ff_in} {s : ff_state} {n : Nat} {R : Nat} (hR : 0 < R) (hon : ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) (hn : R ≤ n) :
    goneOf ((fifo (BitVec 4) 2).annot [] (M.evsFrom (hopEvs αQ ev) i s R n)) <+:
        enteredOf ((fifo (BitVec 4) 2).annot [] (M.evsFrom (hopEvs αQ ev) i s R n)) ∧
      (αQ (M.after i s n)).length ≤ 2 := by
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk)
  have h0 : αQ (M.after i s R) = [] := by
    have : (M.after i s R).st_flop_16 = 0#2 :=
      M.at_reset (fun x => x.in_reset = 1#1) (fun s => s.st_flop_16 = 0#2) hR i s hon
        fun x s hx => by simp [M, ff_next, flop_next, bitvec_nonzero, hx]
    simp [αQ, this]
  obtain ⟨heq, hlen⟩ := order_run 2 (by decide) αQ ev hn h0
    (fun k hk _ => (hc k hk).1) (fun k hk _ => (hc k hk).2)
  exact ⟨heq ▸ List.prefix_append _ _, hlen⟩

/-! ## Progress at the head -/

theorem keeps (x : ff_in) (s : ff_state) (hr : x.in_reset = 0#1) (h : Inv s) (hw : s.st_n ≠ 0#2)
    (ht : x.in_take = 0#1) : (ff_next x s).st_n ≠ 0#2 := by
  obtain ⟨clk, offer, rst, take, xx⟩ := x
  obtain ⟨f16, f20, f24, n, e0, e1⟩ := s
  unfold Inv at h
  obtain ⟨h1, h3, -, -⟩ := h
  simp only at hr h1 h3 hw ht
  subst hr h1 ht
  rcases bv1_cases offer with rfl | rfl <;> rcases bv2_cases f16 with rfl | rfl | rfl | rfl <;>
    simp (config := { decide := true }) [ff_next, flop_next, bool_to_bv1, bitvec_nonzero] at hw h3 ⊢

/-- **An item at the head leaves**: on a run that never resets again, if the consumer asserts `take`
infinitely often, an item presented at `deq` at cycle `n` leaves at some cycle `m ≥ n`. The measure
is the constant 1, which falls on the helpful cycles (`take` asserted): those are the cycles the
item leaves. -/
theorem head_leaves {i : Nat → ff_in} {s : ff_state} {R : Nat} (hR : 0 < R) (hon : ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1)
    (hjust : ∀ n, ∃ m, n ≤ m ∧ (i m).in_take = 1#1) :
    ∀ n, R ≤ n → (M.after i s n).st_n ≠ 0#2 →
      ∃ m, n ≤ m ∧ (i m).in_take = 1#1 ∧ (M.after i s m).st_n ≠ 0#2 := by
  have hinv := inv_at (s := s) hR hon hoff
  have hr := hoff
  intro n hn hw
  have := Pyrope.Progress.eventually (M := M) (fun s => decide (s.st_n ≠ 0#2))
    (fun x s => decide (x.in_take = 1#1 ∧ s.st_n ≠ 0#2)) (fun _ => 1) (fun _ => some ())
    (fun _ _ _ => true) (fun _ x _ => decide (x.in_take = 1#1)) (R := R)
    (fun k hk hwk hfk => by
      have hwk' : (M.after i s k).st_n ≠ 0#2 := by simpa using hwk
      have htk : (i k).in_take = 0#1 := by
        rcases bv1_cases (i k).in_take with h | h
        · exact h
        · simp [h, hwk'] at hfk
      exact decide_eq_true (keeps (i k) (M.after i s k) (hr k hk) (hinv k hk) hwk' htk))
    (fun k hk hwk hfk => by
      refine ⟨Nat.le_refl _, fun hh => ?_, fun _ => ⟨rfl, fun _ _ => rfl⟩⟩
      have hwk' : (M.after i s k).st_n ≠ 0#2 := by simpa using hwk
      simp only [decide_eq_true_eq] at hh
      simp [hh, hwk'] at hfk)
    (fun _ m _ => by
      obtain ⟨m', hm', ht⟩ := hjust m
      exact ⟨m', hm', by simp [ht]⟩)
    n hn (by simpa using hw)
  obtain ⟨m, hm, hf⟩ := this
  simp only [decide_eq_true_eq] at hf
  exact ⟨m, hm, hf⟩

end FfProof

open FfProof in
theorem «ff».«token».«items».«order» : Goals.«ff».«token».«items».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open FfProof in
theorem «ff».«token».«items».«capacity» : Goals.«ff».«token».«items».«capacity» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open FfProof in
theorem «ff».«ensures».«order» : Goals.«ff».«ensures».«order» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.1)

open FfProof in
theorem «ff».«ensures».«avail» : Goals.«ff».«ensures».«avail» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2)
