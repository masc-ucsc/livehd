/-
The goals of `core` (a toy core: one `stage` hop from fetch to `ex`), closed by an inductive
invariant; then the architecture claim (`Pyrope.Arch.arch_run`): the instructions it retires, in
order, are the steps of its architecture.
-/
import core_Goals
import Pyrope.Model
import Pyrope.Bits
import Pyrope.Arch

open core_Lgraph Pyrope.Bits Pyrope.Arch

namespace CoreProof

def M : Pyrope.Model core_in core_state core_out := ⟨core_next, core_comb⟩

set_option maxRecDepth 100000 in
/-- The model's 8-bit wrap of a 9-bit sum (decided over the 512 values). -/
theorem low8 (y : BitVec 9) : (sem_get_mask y (255#9) : BitVec 8) = y.setWidth 8 := by
  have h : ∀ n, n < 512 → (sem_get_mask (BitVec.ofNat 9 n) (255#9) : BitVec 8) =
      (BitVec.ofNat 9 n).setWidth 8 := by decide
  simpa using h y.toNat y.isLt

/-- The model's 3-bit wrap of a 4-bit sum. -/
theorem low3 (y : BitVec 4) : (sem_get_mask y (7#4) : BitVec 3) = y.setWidth 3 := by
  have h : ∀ n, n < 16 → (sem_get_mask (BitVec.ofNat 4 n) (7#4) : BitVec 3) =
      (BitVec.ofNat 4 n).setWidth 3 := by decide
  simpa using h y.toNat y.isLt

/-- The ghost occupied bit of `ex` is `v`, and the instruction at `ex` is the one before `pc`. -/
def Inv (s : core_state) : Prop := s.st_flop_16 = s.st_v ∧ (s.st_v = 1#1 → s.st_pc = s.st_ipc + 1#3)

theorem init (x : core_in) (s : core_state) (hr : x.in_reset = 1#1) : Inv (core_next x s) := by
  obtain ⟨clk, hold, rst⟩ := x
  simp only at hr
  subst hr
  simp [Inv, core_next, flop_next, bitvec_nonzero]

theorem step (x : core_in) (s : core_state) (hr : x.in_reset = 0#1) (h : Inv s) : Inv (core_next x s) := by
  obtain ⟨clk, hold, rst⟩ := x
  obtain ⟨f16, pc, v, ipc, acc⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases hold with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    simp (config := { decide := true }) [Inv, core_next, flop_next, bool_to_bv1, bitvec_nonzero, low3]
      at h2 ⊢ <;>
    (try simp only [low3, bv_zext] at *) <;> (try bv_omega)

theorem bits (x : core_in) (s : core_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    (core_comb x s).out_goal0 = 1 ∧ (core_comb x s).out_goal1 = 1 := by
  obtain ⟨clk, hold, rst⟩ := x
  obtain ⟨f16, pc, v, ipc, acc⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases hold with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    simp (config := { decide := true }) [core_comb, bool_to_bv1, bitvec_nonzero]

theorem goal (bit : core_out → BitVec 1) (hb : ∀ x s, x.in_reset = 0#1 → Inv s → bit (core_comb x s) = 1) :
    M.Goal Goals.Model.Run 2 bit :=
  M.goal_of_reset_inv (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1) Inv (by decide)
    (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk) init step hb

theorem inv_at {i : Nat → core_in} {s : core_state} {n : Nat} (hrun : Goals.Model.Run i s n) :
    ∀ k, 2 ≤ k → Inv (M.after i s k) := fun k hk =>
  M.inv_of_reset (Run := Goals.Model.Run) (fun x => x.in_reset = 1#1) (fun x _ => x.in_reset = 0#1)
    Inv (by decide) (fun _ _ _ h k hk => h.reset_on k hk) (fun _ _ _ h k hk _ => h.reset_off k hk)
    init step i s k hk ⟨hrun.reset_on, hrun.reset_off⟩

/-! ## The architecture -/

/-- The architecture the core implements: from `(pc, acc)`, the instruction at `pc` adds `pc + 1`. -/
def isa : Isa (BitVec 3 × BitVec 8) where
  step a := some (a.1 + 1#3, a.2 + a.1.setWidth 8 + 1#8)
  done _ := false

/-- What a step shows: the sum it writes. -/
def rec (a : BitVec 3 × BitVec 8) : List (BitVec 8) := [a.2 + a.1.setWidth 8 + 1#8]

/-- The architectural state the retired instructions left: the pc of the next instruction to
retire (the one at `ex`, else the one to fetch) and the accumulator. -/
def α (s : core_state) : BitVec 3 × BitVec 8 := (if s.st_v = 1#1 then s.st_ipc else s.st_pc, s.st_acc)

/-- An instruction retires when `ex` holds one and is not held. -/
def retires (x : core_in) (s : core_state) : Bool := decide (s.st_v = 1#1 ∧ x.in_hold = 0#1)

/-- What it shows: the core's output `sum`. -/
def shows (x : core_in) (s : core_state) : List (BitVec 8) :=
  if retires x s then [(core_comb x s).out_sum] else []

theorem cycle (x : core_in) (s : core_state) (hr : x.in_reset = 0#1) (h : Inv s) :
    ArchOK isa rec α retires shows x s (core_next x s) := by
  obtain ⟨clk, hold, rst⟩ := x
  obtain ⟨f16, pc, v, ipc, acc⟩ := s
  unfold Inv at h
  obtain ⟨h1, h2⟩ := h
  simp only at hr h1 h2
  subst hr h1
  rcases bv1_cases hold with rfl | rfl <;> rcases bv1_cases f16 with rfl | rfl <;>
    simp (config := { decide := true }) [ArchOK, isa, Isa.next?, rec, α, retires, shows, core_next,
      core_comb, flop_next, bool_to_bv1, bitvec_nonzero, low8] at h2 ⊢ <;>
    (try simp only [h2, bv_zext, true_and] at *) <;> (try constructor) <;> bv_omega

/-- **The core's retired instructions are the architecture's steps**: on every run from reset, the
sums the core retired, in order, are the architecture's trace from the state at cycle 2 over as
many steps as instructions retired, and its state at cycle `n` is the architecture's after them. -/
theorem retired_steps {i : Nat → core_in} {s : core_state} {n : Nat} (hn : 2 ≤ n)
    (hrun : Goals.Model.Run i s n) :
    M.catFrom shows i s 2 n = isa.trace rec (α (M.after i s 2)) (retired M retires i s 2 n) ∧
      α (M.after i s n) = isa.state (α (M.after i s 2)) (retired M retires i s 2 n) :=
  arch_run isa rec α retires shows hn fun k hk _ =>
    cycle (i k) (M.after i s k) (hrun.reset_off k hk) (inv_at hrun k hk)

/-- From reset, the architecture starts at pc 0 with the accumulator 0. -/
theorem start {i : Nat → core_in} {s : core_state} {n : Nat} (hrun : Goals.Model.Run i s n) :
    α (M.after i s 2) = (0#3, 0#8) := by
  show α (core_next (i 1) (M.after i s 1)) = _
  simp [α, core_next, flop_next, bitvec_nonzero, hrun.reset_on 1 (by decide)]

end CoreProof

open CoreProof in
theorem «core».«token».«i».«stage».«ex» : Goals.«core».«token».«i».«stage».«ex» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal _ fun x s hr h => (bits x s hr h).1)

open CoreProof in
theorem «core».«token».«i».«overwritten».«ex» : Goals.«core».«token».«i».«overwritten».«ex» :=
  M.goal_of_after Goals.Model.after (fun _ _ => rfl) (fun _ _ _ => rfl)
    (goal _ fun x s hr h => (bits x s hr h).2)
