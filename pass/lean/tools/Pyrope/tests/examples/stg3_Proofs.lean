/-
The goals of `stg3` (three `stage` hops `s0 → s1 → s2 → s3`, a stall `hold` at `s2`), closed by an
inductive invariant; then the three hops composed (`Pyrope.Hops.chain_run`): the unit's run refines
the wired product of the three hops' queues, and through it one queue of three tokens, and the
tokens that entered at `s0` are those that left `s3` followed by the ones in the pipeline.
-/
import stg3_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.HopsN

open stg3_Lgraph Pyrope.Bits Pyrope.Token Pyrope.Hops

namespace Stg3Proof

def M : Pyrope.Model stg3_in stg3_state stg3_out := ⟨stg3_next, stg3_comb⟩

/-- Each stage's ghost (occupied bit, carried payload) is the stage's own valid bit and payload. -/
def Inv (s : stg3_state) : Prop :=
  s.st_flop_16 = s.st_v1 ∧ s.st_flop_20 = s.st_v2 ∧ s.st_flop_24 = s.st_v3 ∧
    (s.st_v1 = 1#1 → s.st_flop_28 = s.st_x1) ∧ (s.st_v2 = 1#1 → s.st_flop_32 = s.st_x2) ∧
    (s.st_v3 = 1#1 → s.st_flop_36 = s.st_x3)

theorem init (x : stg3_in) (s : stg3_state) (hr : x.in_reset = 1#1) : Inv (stg3_next x s) := by
  obtain ⟨a, clk, go, hold, rst⟩ := x
  simp only at hr
  subst hr
  simp [Inv, stg3_next, flop_next, bitvec_nonzero]

theorem step (x : stg3_in) (s : stg3_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (stg3_next x s) := by
  obtain ⟨a, clk, go, hold, rst⟩ := x
  obtain ⟨f16, f20, f24, f28, f32, f36, v1, x1, v2, x2, v3, x3⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4, h5, h6⟩ := h
  simp only at hr h1 h2 h3 h4 h5 h6
  subst hr h1 h2 h3
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases hold with rfl | rfl <;>
    rcases bv1_cases f16 with rfl | rfl <;> rcases bv1_cases f20 with rfl | rfl <;>
    rcases bv1_cases f24 with rfl | rfl <;>
    simp (config := { decide := true }) [Inv, stg3_next, flop_next, bool_to_bv1, bitvec_nonzero]
      at h4 h5 h6 ⊢ <;>
    simp_all

theorem bits (x : stg3_in) (s : stg3_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (stg3_comb x s).out_goal0 = 1 ∧ (stg3_comb x s).out_goal1 = 1 ∧ (stg3_comb x s).out_goal2 = 1 ∧
      (stg3_comb x s).out_goal3 = 1 ∧ (stg3_comb x s).out_goal4 = 1 ∧ (stg3_comb x s).out_goal5 = 1 ∧
      (stg3_comb x s).out_goal6 = 1 := by
  obtain ⟨a, clk, go, hold, rst⟩ := x
  obtain ⟨f16, f20, f24, f28, f32, f36, v1, x1, v2, x2, v3, x3⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4, h5, h6⟩ := h
  simp only at hr h1 h2 h3 h4 h5 h6
  subst hr h1 h2 h3
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases hold with rfl | rfl <;>
    rcases bv1_cases f16 with rfl | rfl <;> rcases bv1_cases f20 with rfl | rfl <;>
    rcases bv1_cases f24 with rfl | rfl <;>
    simp (config := { decide := true }) [stg3_comb, bool_to_bv1, bitvec_nonzero] at h4 h5 h6 ⊢ <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : stg3_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (stg3_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

/-- The invariant at every cycle after a reset of `R` cycles. -/
theorem inv_at {i : Nat → stg3_in} {s : stg3_state} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## Three hops in a row -/

/-- The ghost of each hop, `s0 → s1` (`0`), `s1 → s2` (`1`), `s2 → s3` (`2`). -/
def α : Nat → stg3_state → List (BitVec 8)
  | 0, s => if s.st_flop_16 = 1#1 then [s.st_flop_28] else []
  | 1, s => if s.st_flop_20 = 1#1 then [s.st_flop_32] else []
  | _, s => if s.st_flop_24 = 1#1 then [s.st_flop_36] else []

/-- The cycle at each hop's point: the token a stage hands over enters the next hop, and the token
at a point is over when it moves on (`s1` unless `s2` is held, `s2` unless held, `s3` always). -/
def ev : Nat → stg3_in → stg3_state → Cycle (BitVec 8)
  | 0, x, s => { enter := if x.in_go = 1#1 ∧ ¬(x.in_hold = 1#1 ∧ s.st_v1 = 1#1 ∧ s.st_v2 = 1#1)
                   then some x.in_a else none
                 offered := decide (x.in_go = 1#1), valid := decide (s.st_v1 = 1#1)
                 gone := decide (s.st_v1 = 1#1 ∧ ¬(x.in_hold = 1#1 ∧ s.st_v2 = 1#1)), drop := false }
  | 1, x, s => { enter := if s.st_v1 = 1#1 ∧ ¬(x.in_hold = 1#1 ∧ s.st_v2 = 1#1) then some s.st_flop_28 else none
                 offered := decide (s.st_v1 = 1#1), valid := decide (s.st_v2 = 1#1)
                 gone := decide (s.st_v2 = 1#1 ∧ x.in_hold = 0#1), drop := false }
  | _, x, s => { enter := if s.st_v2 = 1#1 ∧ x.in_hold = 0#1 then some s.st_flop_32 else none
                 offered := decide (s.st_v2 = 1#1), valid := decide (s.st_v3 = 1#1)
                 gone := decide (s.st_v3 = 1#1), drop := false }

theorem cycle (x : stg3_in) (s : stg3_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (∀ j, j < 3 → α j (stg3_next x s) = stageNext (α j s) (ev j x s) ∧ stageOK (α j s) (ev j x s) ∧
      (ev j x s).WF) ∧
    (ev 1 x s).enter = leaving (α 0 s) (ev 0 x s) ∧ (ev 2 x s).enter = leaving (α 1 s) (ev 1 x s) := by
  obtain ⟨a, clk, go, hold, rst⟩ := x
  obtain ⟨f16, f20, f24, f28, f32, f36, v1, x1, v2, x2, v3, x3⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4, h5, h6⟩ := h
  simp only at hr h1 h2 h3 h4 h5 h6
  subst hr h1 h2 h3
  refine ⟨fun j hj => ?_, ?_⟩
  · obtain rfl | rfl | rfl : j = 0 ∨ j = 1 ∨ j = 2 := by omega
    all_goals
      rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases hold with rfl | rfl <;>
        rcases bv1_cases f16 with rfl | rfl <;> rcases bv1_cases f20 with rfl | rfl <;>
        rcases bv1_cases f24 with rfl | rfl <;>
        simp (config := { decide := true }) [α, ev, stageNext, stageOK, Cycle.WF, stg3_next, flop_next,
          bool_to_bv1, bitvec_nonzero] at h4 h5 h6 ⊢ <;>
        simp_all
  · rcases bv1_cases hold with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
      rcases bv1_cases f20 with rfl | rfl <;>
      simp (config := { decide := true }) [α, ev, leaving, overValues] at h4 h5 ⊢ <;>
      simp_all

/-- **`stg3` is one queue of three**: on every run from reset, the unit's run refines the wired
product of its three hops (`Hops.chainSpec`) and one queue of capacity three (`fifo _ 3`); the
payloads that entered at `s0` are those that left `s3`, followed by the ones in the pipeline (the
oldest first), and at most three are in it. -/
theorem chain {i : Nat → stg3_in} {s : stg3_state} {n R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1)
    (hn : R ≤ n) :
    (chainExec M 3 α ev i s R n).Refines (chainSpec (fun _ => 1) 3) ∧
      ((chainExec M 3 α ev i s R n).map (chain_refines (fun _ => 1) 3 (by decide))).Refines
        (fifo (BitVec 8) (capSum (fun _ => 1) 3)) ∧
      enteredOf ((fifo (BitVec 8) 1).annot [] (M.evsFrom (hopEvs (α 0) (ev 0)) i s R n)) =
        goneOf ((fifo (BitVec 8) 1).annot [] (M.evsFrom (hopEvs (α 2) (ev 2)) i s R n)) ++
          inside (fun j => α j (M.after i s n)) 3 ∧
      (inside (fun j => α j (M.after i s n)) 3).length ≤ 3 := by
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk)
  have hsc : ∀ j, j < 3 → ∀ k, R ≤ k → _ := fun j hj k hk =>
    stage_cycle (α j (M.after i s k)) (ev j (i k) (M.after i s k))
      (by obtain rfl | rfl | rfl : j = 0 ∨ j = 1 ∨ j = 2 := by omega
          all_goals simp only [α]; split <;> simp)
      ((hc k hk).1 j hj).2.2 ((hc k hk).1 j hj).2.1
  have h0 : ∀ j, j < 3 → α j (M.after i s R) = [] := by
    have hz : (M.after i s R).st_flop_16 = 0#1 ∧ (M.after i s R).st_flop_20 = 0#1 ∧
        (M.after i s R).st_flop_24 = 0#1 :=
      M.at_reset (fun x => x.in_reset = 1#1)
        (fun s => s.st_flop_16 = 0#1 ∧ s.st_flop_20 = 0#1 ∧ s.st_flop_24 = 0#1) hR i s hon
        fun x s hx => by simp [M, stg3_next, flop_next, bitvec_nonzero, hx]
    intro j hj
    obtain rfl | rfl | rfl : j = 0 ∨ j = 1 ∨ j = 2 := by omega
    all_goals simp [α, hz]
  have := chain_run (M := M) (fun _ => 1) 3 (by decide) (fun _ _ => by decide) α ev hn h0
    (fun j hj k hk _ => ((hc k hk).1 j hj).1.trans (hsc j hj k hk).2.2)
    (fun j hj k hk _ => ⟨(hsc j hj k hk).1, (hsc j hj k hk).2.1⟩)
    (fun j hj0 hj k hk _ => by
      obtain rfl | rfl : j = 1 ∨ j = 2 := by omega
      · exact (hc k hk).2.1
      · exact (hc k hk).2.2)
    (fun j hj k _ _ => by
      obtain rfl | rfl : j = 0 ∨ j = 1 := by omega
      all_goals rfl)
  simpa [capSum] using this

end Stg3Proof

open Stg3Proof in
theorem «stg3».«token».«t».«stage».«s1» : Goals.«stg3».«token».«t».«stage».«s1» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open Stg3Proof in
theorem «stg3».«token».«t».«overwritten».«s1» : Goals.«stg3».«token».«t».«overwritten».«s1» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open Stg3Proof in
theorem «stg3».«token».«t».«stage».«s2» : Goals.«stg3».«token».«t».«stage».«s2» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.1)

open Stg3Proof in
theorem «stg3».«token».«t».«overwritten».«s2» : Goals.«stg3».«token».«t».«overwritten».«s2» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.1)

open Stg3Proof in
theorem «stg3».«token».«t».«stage».«s3» : Goals.«stg3».«token».«t».«stage».«s3» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.2.1)

open Stg3Proof in
theorem «stg3».«token».«t».«overwritten».«s3» : Goals.«stg3».«token».«t».«overwritten».«s3» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.2.2.1)

open Stg3Proof in
theorem «stg3».«ensures».«payload» : Goals.«stg3».«ensures».«payload» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.2.2.2)
