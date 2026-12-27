/-
The goals of `stg` (two `stage` hops `s0 → s1 → s2`, with a stall `hold` and a kill at `s1`),
closed by an inductive invariant; then the two hops composed (`Pyrope.Hops.two_run`) and the claim
`ensures[t](o == a)` read as a token-atomic claim (`Pyrope.Atomic.atomic_run`): the outputs are the
inputs, one token at a time.
-/
import stg_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Atomic

open stg_Lgraph Pyrope.Bits Pyrope.Token Pyrope.Hops Pyrope.Atomic

namespace StgProof

def M : Pyrope.Model stg_in stg_state stg_out := ⟨stg_next, stg_comb⟩

/-- Each stage's ghost (occupied bit, carried payload) is the stage's own valid bit and payload. -/
def Inv (s : stg_state) : Prop :=
  s.st_flop_16 = s.st_v1 ∧ s.st_flop_20 = s.st_v2 ∧ (s.st_v1 = 1#1 → s.st_flop_24 = s.st_x1) ∧
    (s.st_v2 = 1#1 → s.st_flop_28 = s.st_x2)

theorem init (x : stg_in) (s : stg_state) (hr : x.in_reset = 1#1) : Inv (stg_next x s) := by
  obtain ⟨a, clk, go, hold, kill, rst⟩ := x
  simp only at hr
  subst hr
  simp [Inv, stg_next, flop_next, bitvec_nonzero]

theorem step (x : stg_in) (s : stg_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (stg_next x s) := by
  obtain ⟨a, clk, go, hold, kill, rst⟩ := x
  obtain ⟨f16, f20, f24, f28, v1, x1, v2, x2⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1 h2
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases hold with rfl | rfl <;>
    rcases bv1_cases kill with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    rcases bv1_cases f20 with rfl | rfl <;>
    simp (config := { decide := true }) [Inv, stg_next, flop_next, bool_to_bv1, bitvec_nonzero] at h3 h4 ⊢ <;>
    simp_all

theorem bits (x : stg_in) (s : stg_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (stg_comb x s).out_goal0 = 1 ∧ (stg_comb x s).out_goal1 = 1 ∧ (stg_comb x s).out_goal2 = 1 ∧
      (stg_comb x s).out_goal3 = 1 ∧ (stg_comb x s).out_goal4 = 1 ∧ (stg_comb x s).out_goal5 = 1 := by
  obtain ⟨a, clk, go, hold, kill, rst⟩ := x
  obtain ⟨f16, f20, f24, f28, v1, x1, v2, x2⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1 h2
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases hold with rfl | rfl <;>
    rcases bv1_cases kill with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    rcases bv1_cases f20 with rfl | rfl <;>
    simp (config := { decide := true }) [stg_comb, bool_to_bv1, bitvec_nonzero] at h3 h4 ⊢ <;>
    simp_all

/-- The ghost of hop `s0 → s1` (occupied bit `st_flop_16`, carried `a` in `st_flop_24`). -/
def αA (s : stg_state) : List (BitVec 8) := if s.st_flop_16 = 1#1 then [s.st_flop_24] else []
/-- The ghost of hop `s1 → s2` (`st_flop_20`, `st_flop_28`). -/
def αB (s : stg_state) : List (BitVec 8) := if s.st_flop_20 = 1#1 then [s.st_flop_28] else []

/-- The cycle at `s1`: `s0` hands over `a` unless `s1` holds a stalled token; `s1`'s token is over
when it moves on (not held) or is killed. -/
def evA (x : stg_in) (s : stg_state) : Cycle (BitVec 8) where
  enter := if x.in_go = 1#1 ∧ ¬(x.in_hold = 1#1 ∧ s.st_v1 = 1#1) then some x.in_a else none
  offered := decide (x.in_go = 1#1)
  valid := decide (s.st_v1 = 1#1)
  gone := decide (s.st_v1 = 1#1 ∧ (x.in_kill = 1#1 ∨ x.in_hold = 0#1))
  drop := decide (x.in_kill = 1#1)

/-- The cycle at `s2`: `s1` hands over its token when it moves on; `s2`'s token leaves at once. -/
def evB (x : stg_in) (s : stg_state) : Cycle (BitVec 8) where
  enter := if s.st_v1 = 1#1 ∧ x.in_kill = 0#1 ∧ x.in_hold = 0#1 then some s.st_flop_24 else none
  offered := decide (s.st_v1 = 1#1 ∧ x.in_kill = 0#1)
  valid := decide (s.st_v2 = 1#1)
  gone := decide (s.st_v2 = 1#1)
  drop := false

/-- The token retired at `s2`: the `a` it carried, and the output `o`. -/
def retire (x : stg_in) (s : stg_state) : Option (BitVec 8 × BitVec 8) :=
  (leaving (αB s) (evB x s)).map fun d => (d, s.st_x2)

theorem cycle (x : stg_in) (s : stg_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (αA (stg_next x s) = stageNext (αA s) (evA x s) ∧ stageOK (αA s) (evA x s) ∧ (evA x s).WF) ∧
    (αB (stg_next x s) = stageNext (αB s) (evB x s) ∧ stageOK (αB s) (evB x s) ∧ (evB x s).WF) ∧
    (evB x s).enter = leaving (αA s) (evA x s) ∧
    AtomicOK (fun (_ : Unit) d => ((), d)) (fun _ => ()) retire x s (stg_next x s) := by
  obtain ⟨a, clk, go, hold, kill, rst⟩ := x
  obtain ⟨f16, f20, f24, f28, v1, x1, v2, x2⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2, h3, h4⟩ := h
  simp only at hr h1 h2 h3 h4
  subst hr h1 h2
  rcases bv1_cases go with rfl | rfl <;> rcases bv1_cases hold with rfl | rfl <;>
    rcases bv1_cases kill with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    rcases bv1_cases f20 with rfl | rfl <;>
    simp (config := { decide := true }) [αA, αB, evA, evB, retire, stageNext, stageOK, Cycle.WF,
      leaving, overValues, AtomicOK, stg_next, flop_next, bool_to_bv1, bitvec_nonzero] at h3 h4 ⊢ <;>
    simp_all

/-- The invariant at every cycle after a reset of `R` cycles. -/
theorem inv_at {i : Nat → stg_in} {s : stg_state} {R : Nat} (hR : 0 < R) (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

theorem seqOut_id : ∀ (ds : List (BitVec 8)), seqOut (fun (_ : Unit) d => ((), d)) () ds = ds
  | [] => rfl
  | d :: ds => by simp [seqOut, seqOut_id ds]

/-- **`stg` is one token at a time**: over every run from reset, the outputs `o` of the tokens that
left `s2` are the inputs `a` they were accepted with at `s0`, in order, none twice; with no kill
they are the first ones accepted. Two `stage` hops composed (`Hops.two_run`), and the claim
`ensures[t](o == a)` read as a token-atomic claim (`Atomic.atomic_run`). -/
theorem one_at_a_time {i : Nat → stg_in} {s : stg_state} {n : Nat} {R : Nat} (hR : 0 < R) (hon : ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) (hn : R ≤ n) :
    let outs := M.catFrom (fun x s => (retire x s).toList.map Prod.snd) i s R n
    let acc := enteredOf ((fifo (BitVec 8) 1).annot [] (M.evsFrom (hopEvs αA evA) i s R n))
    List.Sublist outs acc ∧ ((∀ k, R ≤ k → k < n → (i k).in_kill = 0#1) → outs <+: acc) := by
  intro outs acc
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk) (inv_at hR hon hoff k hk)
  have hlenA : ∀ k, (αA (M.after i s k)).length ≤ 1 := fun k => by unfold αA; split <;> simp
  have hlenB : ∀ k, (αB (M.after i s k)).length ≤ 1 := fun k => by unfold αB; split <;> simp
  have sA := fun k (hk : R ≤ k) => stage_cycle _ _ (hlenA k) (hc k hk).1.2.2 (hc k hk).1.2.1
  have sB := fun k (hk : R ≤ k) => stage_cycle _ _ (hlenB k) (hc k hk).2.1.2.2 (hc k hk).2.1.2.1
  have hreset : (M.after i s R).st_flop_16 = 0#1 ∧ (M.after i s R).st_flop_20 = 0#1 :=
    M.at_reset (fun x => x.in_reset = 1#1) (fun s => s.st_flop_16 = 0#1 ∧ s.st_flop_20 = 0#1) hR i s hon
      fun x s hx => by simp [M, stg_next, flop_next, bitvec_nonzero, hx]
  have hA0 : αA (M.after i s R) = [] := by simp [αA, hreset.1]
  have hB0 : αB (M.after i s R) = [] := by simp [αB, hreset.2]
  have stepA := fun k (hk : R ≤ k) (_ : k < n) => ((hc k hk).1.1.trans (sA k hk).2.2)
  have okA := fun k (hk : R ≤ k) (_ : k < n) => (⟨(sA k hk).1, (sA k hk).2.1⟩ : _ ∧ _)
  have stepB := fun k (hk : R ≤ k) (_ : k < n) => ((hc k hk).2.1.1.trans (sB k hk).2.2)
  have okB := fun k (hk : R ≤ k) (_ : k < n) => (⟨(sB k hk).1, (sB k hk).2.1⟩ : _ ∧ _)
  obtain ⟨hsub, hnodrop⟩ := two_run 1 1 (by decide) (by decide) αA αB evA evB hn hA0 hB0
    stepA okA stepB okB (fun k hk _ => (hc k hk).2.2.1)
  have hrun' := atomic_run (fun (_ : Unit) d => ((), d)) (fun _ => ()) retire hn
    (fun k hk _ => (hc k hk).2.2.2)
  rw [seqOut_id] at hrun'
  have hins := retired_left 1 (by decide) αB evB (fun _ s => s.st_x2) hn hB0 stepB okB
  have houts : outs = leftOf ((fifo (BitVec 8) 1).annot [] (M.evsFrom (hopEvs αB evB) i s R n)) := by
    show M.catFrom _ i s R n = _
    rw [hrun'.1]; exact hins
  refine ⟨houts ▸ hsub, fun hkill => ?_⟩
  have hgl := gone_left 1 (by decide) αB evB hn hB0 stepB okB (fun _ _ _ => rfl)
  obtain ⟨heq, -⟩ := hnodrop (fun k hk hkn => by simp [evA, hkill k hk hkn])
  rw [houts, ← hgl]
  show _ <+: enteredOf _
  rw [heq]
  exact List.prefix_append _ _

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : stg_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (stg_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

end StgProof

open StgProof in
theorem «stg».«token».«t».«stage».«s1» : Goals.«stg».«token».«t».«stage».«s1» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open StgProof in
theorem «stg».«token».«t».«overwritten».«s1» : Goals.«stg».«token».«t».«overwritten».«s1» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.1)

open StgProof in
theorem «stg».«token».«t».«stage».«s2» : Goals.«stg».«token».«t».«stage».«s2» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.1)

open StgProof in
theorem «stg».«token».«t».«overwritten».«s2» : Goals.«stg».«token».«t».«overwritten».«s2» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.1)

open StgProof in
theorem «stg».«ensures».«payload» : Goals.«stg».«ensures».«payload» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.2.1)

open StgProof in
theorem «stg».«assert».«carry» : Goals.«stg».«assert».«carry» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2.2.2.2.2)
