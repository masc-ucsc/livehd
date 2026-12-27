/-
The goals of `unit` (one slot answering a request with its tag; token `op` with rule `tag`), closed
by an inductive invariant over the ghost tag set; then what `tag` means for it
(`Pyrope.Token.tag_run`): on each tag, the answers leave in the order the requests entered, one at a
time.
-/
import unit_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Token

open unit_Lgraph Pyrope.Bits Pyrope.Token

namespace UnitProof

def M : Pyrope.Model unit_in unit_state unit_out := ⟨unit_next, unit_comb⟩

/-- The ghost tag set of `op` (`st_flop_96`) has the bit of the tag in use, and the ghost value of
the arbitrary tag (`st_flop_100`, never written) is the value held while that tag is in use. -/
def Inv (s : unit_state) : Prop :=
  s.st_flop_96 = (if s.st_busy = 1#1 then 1#4 <<< s.st_t.toNat else 0#4) ∧
    (s.st_busy = 1#1 → s.st_t = s.st_flop_100 → s.st_flop_16 = s.st_d)

theorem init (x : unit_in) (s : unit_state) (hr : x.in_reset = 1#1) : Inv (unit_next x s) := by
  obtain ⟨clk, rd, rst, rt, rv, take⟩ := x
  simp only at hr
  subst hr
  simp [Inv, unit_next, flop_next, bitvec_nonzero]

theorem step (x : unit_in) (s : unit_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    Inv (unit_next x s) := by
  obtain ⟨clk, rd, rst, rt, rv, take⟩ := x
  obtain ⟨f16, busy, t, d, f96, g⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases busy with rfl | rfl <;> rcases bv2_cases t with rfl | rfl | rfl | rfl <;>
    rcases bv2_cases g with rfl | rfl | rfl | rfl <;> rcases bv2_cases rt with rfl | rfl | rfl | rfl <;>
    rcases bv1_cases rv with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    simp (config := { decide := true }) [Inv, unit_next, flop_next, bool_to_bv1, bitvec_nonzero]
      at h2 ⊢ <;>
    simp_all

theorem bits (x : unit_in) (s : unit_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (unit_comb x s).out_goal0 = 1 ∧ (unit_comb x s).out_goal2 = 1 := by
  obtain ⟨clk, rd, rst, rt, rv, take⟩ := x
  obtain ⟨f16, busy, t, d, f96, g⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases busy with rfl | rfl <;> rcases bv2_cases t with rfl | rfl | rfl | rfl <;>
    rcases bv2_cases g with rfl | rfl | rfl | rfl <;> rcases bv2_cases rt with rfl | rfl | rfl | rfl <;>
    rcases bv1_cases rv with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
    simp (config := { decide := true }) [unit_comb, bool_to_bv1, bitvec_nonzero] at h2 ⊢ <;>
    simp_all

/-- Every goal of the unit, for a reset of any length `R` (taken from the Goals file's `Run`). -/
theorem goal {R : Nat} {bit : unit_out → BitVec 1} (hR : 0 < R)
    (hon : ∀ i s n, Goals.Model.Run i s n → ∀ k, k < R → (i k).in_reset = 1#1)
    (hoff : ∀ i s n, Goals.Model.Run i s n → ∀ k, R ≤ k → k ≤ n → (i k).in_reset = 0#1)
    (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (unit_comb x s) = 1) :
    M.Goal Goals.Model.Run R bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR hon hoff init step hb

/-- The invariant at every cycle after a reset of `R` cycles. -/
theorem inv_at {i : Nat → unit_in} {s : unit_state} {R : Nat} (hR : 0 < R) (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) :
    ∀ k, R ≤ k → Inv (M.after i s k) :=
  M.inv_from_reset (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv hR i s hon hoff init step

/-! ## What `tag` means for `unit` -/

/-- The slots of `op`, one per tag: the value held under the tag in use. -/
def α (s : unit_state) (x : BitVec 2) : Option (BitVec 8) :=
  if s.st_busy = 1#1 ∧ s.st_t = x then some s.st_d else none

/-- The cycle at `resp`: a request enters with its tag while the slot is free; `resp` presents the
held tag, and its token leaves when taken. -/
def ev (x : unit_in) (s : unit_state) : TagCycle (BitVec 2) (BitVec 8) where
  enter := if x.in_rv = 1#1 ∧ s.st_busy = 0#1 then some (x.in_rt, x.in_rd) else none
  valid := decide (s.st_busy = 1#1)
  tag := s.st_t
  gone := decide (s.st_busy = 1#1 ∧ x.in_take = 1#1)
  drop := false

theorem cycle (x : unit_in) (s : unit_state) (hr : x.in_reset = 0#1) :
    α (unit_next x s) = tagNext (α s) (ev x s) ∧ tagOK (α s) (ev x s) ∧ (ev x s).WF := by
  obtain ⟨clk, rd, rst, rt, rv, take⟩ := x
  obtain ⟨f16, busy, t, d, f96, g⟩ := s
  simp only at hr
  subst hr
  refine ⟨funext fun y => ?_, ?_, ?_⟩
  · rcases bv1_cases busy with rfl | rfl <;> rcases bv2_cases t with rfl | rfl | rfl | rfl <;>
      rcases bv2_cases rt with rfl | rfl | rfl | rfl <;> rcases bv2_cases y with rfl | rfl | rfl | rfl <;>
      rcases bv1_cases rv with rfl | rfl <;> rcases bv1_cases take with rfl | rfl <;>
      simp (config := { decide := true }) [α, ev, tagNext, through, upd, unit_next, flop_next,
        bool_to_bv1, bitvec_nonzero]
  · rcases bv1_cases busy with rfl | rfl <;> rcases bv1_cases rv with rfl | rfl <;>
      simp [tagOK, α, ev]
  · rcases bv1_cases busy with rfl | rfl <;> simp [TagCycle.WF, ev]

/-- **On each tag, `unit` answers in order, one at a time**: on every run from reset, for every tag
`t`, the values answered with `t` are a prefix of the values requested with `t`, and at most one is
held. -/
theorem per_tag {i : Nat → unit_in} {s : unit_state} {n : Nat} {R : Nat} (hR : 0 < R)
    (hon : ∀ k, k < R → (i k).in_reset = 1#1) (hoff : ∀ k, R ≤ k → (i k).in_reset = 0#1) (hn : R ≤ n)
    (t : BitVec 2) :
    goneOf (onTagA t ((tagged (BitVec 8) (BitVec 2)).annot (α (M.after i s R))
        (M.evsFrom (fun x s => tagEvs (α s) (ev x s)) i s R n))) <+:
      enteredOf (onTagA t ((tagged (BitVec 8) (BitVec 2)).annot (α (M.after i s R))
        (M.evsFrom (fun x s => tagEvs (α s) (ev x s)) i s R n))) ∧
    (α (M.after i s n) t).toList.length ≤ 1 := by
  have hc := fun k (hk : R ≤ k) => cycle (i k) (M.after i s k) (hoff k hk)
  have h0 : ∀ x, α (M.after i s R) x = none := by
    intro x
    have : (M.after i s R).st_busy = 0#1 :=
      M.at_reset (fun x => x.in_reset = 1#1) (fun s => s.st_busy = 0#1) hR i s hon
        fun x s hx => by simp [M, unit_next, flop_next, bitvec_nonzero, hx]
    simp [α, this]
  have heq := tag_run α ev hn h0 (fun k hk _ => (hc k hk).2.2) (fun k hk _ => (hc k hk).1)
    (fun k hk _ => (hc k hk).2.1) t
  refine ⟨?_, by cases α (M.after i s n) t <;> simp⟩
  rw [heq]
  exact List.prefix_append _ _

end UnitProof

open UnitProof in
theorem «unit».«token».«op».«tag».«resp» : Goals.«unit».«token».«op».«tag».«resp» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).1)

open UnitProof in
theorem «unit».«ensures».«echo» : Goals.«unit».«ensures».«echo» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
      fun x s hr h => (bits x s hr h).2)
