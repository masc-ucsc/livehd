/-
The goals of `formal.refines` for `lag2` against `lag1` (the product unit `refines_lag2`, with
`formal.refines_within=1`), closed by an inductive invariant that ties the lag queue to the two
versions' stages; then what the goals mean (`Pyrope.Refines`): `lag2`'s tokens are `lag1`'s, in
order, never earlier, at most two behind (`refines_prefix`), and each token `lag2` owes comes after
at most one cycle (`within_eventually`).
-/
import refines_lag2_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Refines

open refines_lag2_Lgraph Pyrope.Bits Pyrope.Refines

namespace LagProof

def M : Pyrope.Model refines_lag2_in refines_lag2_state refines_lag2_out :=
  ⟨refines_lag2_next, refines_lag2_comb⟩

/-- Both versions take every token as it arrives, so nothing waits on the input side; `lag1`'s stage
holds what `lag2`'s first stage holds; the lag queue holds `lag2`'s second stage, which `lag1`
delivered the cycle before. -/
def Inv (s : refines_lag2_state) : Prop :=
  s.st_rf_t_il = 0#2 ∧ s.st_rf_t_io = 0#2 ∧ s.st_rf_t_in = 0#2 ∧
    s.st_rf_o_x2e_v = s.st_rf_n_x2e_v1 ∧ (s.st_rf_o_x2e_v = 1#1 → s.st_rf_o_x2e_d = s.st_rf_n_x2e_d1) ∧
    s.st_rf_t_o_ql = (if s.st_rf_n_x2e_v2 = 1#1 then 1#2 else 0#2) ∧
    (s.st_rf_n_x2e_v2 = 1#1 →
      (if s.st_rf_t_o_q_h = 0#1 then s.st_rf_t_o_q0_od else s.st_rf_t_o_q1_od) = s.st_rf_n_x2e_d2)

theorem init (x : refines_lag2_in) (s : refines_lag2_state) (hr : x.in_reset = 1#1) :
    Inv (refines_lag2_next x s) := by
  obtain ⟨clk, id, iv, rst⟩ := x
  simp only at hr
  subst hr
  simp [Inv, refines_lag2_next, flop_next, bitvec_nonzero]

theorem step (x : refines_lag2_in) (s : refines_lag2_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    Inv (refines_lag2_next x s) := by
  obtain ⟨clk, id, iv, rst⟩ := x
  obtain ⟨ih, il, io, inn, i0, i1, qh, ql, q0, q1, rc, s0, s1, v, d, v1, d1, v2, d2⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4, h5, h6, h7⟩ := h
  simp only at hr h1 h2 h3 h4 h5 h6 h7
  subst hr h1 h2 h3 h4
  rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases v with rfl | rfl <;>
    rcases bv1_cases v2 with rfl | rfl <;> rcases bv1_cases qh with rfl | rfl <;>
    simp (config := { decide := true }) at h6 <;> subst h6 <;>
    simp (config := { decide := true }) [Inv, refines_lag2_next, flop_next, bool_to_bv1,
      bitvec_nonzero] at h5 h7 ⊢ <;>
    simp_all

theorem bits (x : refines_lag2_in) (s : refines_lag2_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (refines_lag2_comb x s).out_goal1 = 1 ∧ (refines_lag2_comb x s).out_goal2 = 1 ∧
      (refines_lag2_comb x s).out_goal3 = 1 := by
  obtain ⟨clk, id, iv, rst⟩ := x
  obtain ⟨ih, il, io, inn, i0, i1, qh, ql, q0, q1, rc, s0, s1, v, d, v1, d1, v2, d2⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4, h5, h6, h7⟩ := h
  simp only at hr h1 h2 h3 h4 h5 h6 h7
  subst hr h1 h2 h3 h4
  rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases v with rfl | rfl <;>
    rcases bv1_cases v2 with rfl | rfl <;> rcases bv1_cases qh with rfl | rfl <;>
    simp (config := { decide := true }) at h6 <;> subst h6 <;>
    simp (config := { decide := true }) [refines_lag2_comb, bool_to_bv1, bitvec_nonzero] at h5 h7 ⊢ <;>
    simp_all

/-- Every goal of the product, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : refines_lag2_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (refines_lag2_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

/-- The invariant at every cycle after a reset of `R` cycles. -/
theorem inv_at {i : Nat → refines_lag2_in} {s : refines_lag2_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## What the goals mean -/

/-- A slot of the lag queue's ring of two. -/
def slot (s : refines_lag2_state) (b : BitVec 1) : BitVec 8 :=
  if b = 0#1 then s.st_rf_t_o_q0_od else s.st_rf_t_o_q1_od

/-- The lag queue, oldest first: what `lag1` delivered and `lag2` did not yet. -/
def lagQ (s : refines_lag2_state) : List (BitVec 8) :=
  if s.st_rf_t_o_ql = 0#2 then [] else if s.st_rf_t_o_ql = 1#2 then [slot s s.st_rf_t_o_q_h]
  else [slot s s.st_rf_t_o_q_h, slot s (s.st_rf_t_o_q_h + 1#1)]

/-- The two versions' events at `o`: each version's delivery, read at its ports. -/
def ev (x : refines_lag2_in) (s : refines_lag2_state) : Cycle (BitVec 8) where
  old := if (refines_lag2_comb x s).out_old_ov = 1#1 then some (refines_lag2_comb x s).out_old_od else none
  new := if (refines_lag2_comb x s).out_new_ov = 1#1 then some (refines_lag2_comb x s).out_new_od else none

theorem cycle (x : refines_lag2_in) (s : refines_lag2_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    lagQ (refines_lag2_next x s) = lagNext (lagQ s) (ev x s) ∧ SameOK (lagQ s) (ev x s) ∧
      LagOK 2 (lagQ s) (ev x s) ∧ (lagQ s ≠ [] → (ev x s).new = (lagQ s).head?) := by
  obtain ⟨clk, id, iv, rst⟩ := x
  obtain ⟨ih, il, io, inn, i0, i1, qh, ql, q0, q1, rc, s0, s1, v, d, v1, d1, v2, d2⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4, h5, h6, h7⟩ := h
  simp only at hr h1 h2 h3 h4 h5 h6 h7
  subst hr h1 h2 h3 h4
  rcases bv1_cases iv with rfl | rfl <;> rcases bv1_cases v with rfl | rfl <;>
    rcases bv1_cases v2 with rfl | rfl <;> rcases bv1_cases qh with rfl | rfl <;>
    simp (config := { decide := true }) at h6 <;> subst h6 <;>
    simp (config := { decide := true }) [lagQ, slot, ev, lagNext, lagPop, lagPush, pushed, SameOK,
      LagOK, refines_lag2_next, refines_lag2_comb, flop_next, bool_to_bv1, bitvec_nonzero] at h5 h7 ⊢ <;>
    simp_all

theorem lagQ_reset {i : Nat → refines_lag2_in} {s : refines_lag2_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) : lagQ (M.after i s R) = [] := by
  have : (M.after i s R).st_rf_t_o_ql = 0#2 :=
    M.at_reset (fun x => x.in_reset = 1#1) (fun s => s.st_rf_t_o_ql = 0#2) hR i s hon
      fun x s hx => by simp [M, refines_lag2_next, flop_next, bitvec_nonzero, hx]
  simp [lagQ, this]

/-- **`lag2` refines `lag1`**: on every run from reset, the tokens `lag2` delivered at `o` are a
prefix of those `lag1` delivered (the same tokens, in the same order, never earlier), and `lag1` is
at most two ahead. -/
theorem refines {i : Nat → refines_lag2_in} {s : refines_lag2_state} {n R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1)
    (hn : R ≤ n) :
    stream M (fun x s => (ev x s).new) i s R n <+: stream M (fun x s => (ev x s).old) i s R n ∧
      (stream M (fun x s => (ev x s).old) i s R n).length ≤
        (stream M (fun x s => (ev x s).new) i s R n).length + 2 := by
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk)
  exact refines_prefix 2 (by decide) lagQ ev hn (lagQ_reset hR hon)
    (fun k hk _ => (hc k hk).1) (fun k hk _ => ⟨(hc k hk).2.1, (hc k hk).2.2.1⟩)

/-- **Each token `lag2` owes comes within one ready cycle** (`refines.t.within` with `N = 1`; the
receiver is always ready): the token at the head of the lag queue at cycle `n` is the one `lag2`
delivers at a cycle `n + L`, with at most one ready cycle before it. -/
theorem within {i : Nat → refines_lag2_in} {s : refines_lag2_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ n, R ≤ n → lagQ (M.after i s n) ≠ [] →
      ∃ L, (ev (i (n + L)) (M.after i s (n + L))).new = (lagQ (M.after i s n)).head? ∧
        Pyrope.Progress.countFrom (fun _ => true) n L ≤ 1 := by
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk)
  intro n hn hq
  obtain ⟨L, h1, h2⟩ := within_eventually (M := M) 1 lagQ ev (fun _ _ => true) (fun _ => 0)
    (fun k hk => (hc k hk).1) (fun k hk => (hc k hk).2.1)
    (fun k hk hq hnone => by rw [(hc k hk).2.2.2 hq] at hnone; cases h : lagQ (M.after i s k) with
      | nil => exact absurd h hq
      | cons a t => rw [h] at hnone; cases hnone)
    (fun k hk _ hq _ => by
      rw [(hc k hk).2.2.2 hq]
      cases h : lagQ (M.after i s k) with
      | nil => exact absurd h hq
      | cons a t => rfl)
    (fun m => ⟨m, Nat.le_refl _, rfl⟩) n hn hq
  exact ⟨L, h1, by simpa using h2⟩

end LagProof

open LagProof in
theorem «refines_lag2».«refines».«t» : Goals.«refines_lag2».«refines».«t» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open LagProof in
theorem «refines_lag2».«refines».«t».«lag» : Goals.«refines_lag2».«refines».«t».«lag» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open LagProof in
theorem «refines_lag2».«refines».«t».«within» : Goals.«refines_lag2».«refines».«t».«within» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2)
