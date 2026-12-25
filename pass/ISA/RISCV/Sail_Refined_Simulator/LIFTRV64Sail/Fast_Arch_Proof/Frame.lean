/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: RV64_Arch_Model's step, framed

What the slow path needs of `RV64_Arch_Model`'s driver step to convert its state back to `Fast_Engine`'s, for every step
(no class of steps):
- **the footprint is the fold's**: `Fast_Engine.footprint` (the bytes the slow path copies back) is the text of
  `Sail_Bridge.foldFoot` (`Arch_Facts/Fold.lean`), so the two are equal (`footprint_eq`, by `rfl`), and a byte is in
  its list exactly when the fold writes it (`mem_footList_iff`); with `Arch_Facts`' frame (`driverStep_frame_all`:
  memory changes only there; `driverStep_high`: never at or above 2^32), the copy-back brings the pages up to date;
- after a step, `nextPC` equals `pc` (`try_step_pc`, `driverStep_pc`);
- the driver's tick count stays 0 or 1 (`driverStep_cnt`).
-/
import LIFTRV64Sail.Arch_Facts.Fold
import LIFTRV64Sail.Fast_Engine.Step

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV

/-- **The slow path's footprint is the fold's** (`Sail_Bridge.foldFoot`, whose text it copies). -/
theorem footprint_eq : Fast_Engine.footprint = Sail_Bridge.foldFoot := rfl

/-- A byte is in a footprint's list exactly when it lies in the footprint's range. -/
theorem mem_footList_iff (f : Option (Nat × Nat)) (k : Nat) :
    k ∈ footList f ↔ match f with
      | some (pa, wd) => pa ≤ k ∧ k < pa + wd
      | none => False := by
  rcases f with _ | ⟨pa, wd⟩
  · simp [footList]
  · simp only [footList, List.mem_map, List.mem_range]
    constructor
    · rintro ⟨i, hi, rfl⟩; omega
    · intro h; exact ⟨k - pa, by omega, by omega⟩

/-- A byte the slow path does not copy back is one the step does not write. -/
theorem not_foldIn_of (a : RV64_Arch_Model.Machine) (st : RV64_Arch_Model.Step) (k : Nat)
    (h : k ∉ footList (footprint a st)) : ¬ Sail_Bridge.foldIn a st k := by
  intro hf
  apply h
  rw [mem_footList_iff, footprint_eq]
  unfold Sail_Bridge.foldIn at hf
  exact hf

/-- `try_step` ends with `tick_pc`, then the `minstret` update. -/
theorem try_step_shape (a : RV64_Arch_Model.Machine) : ∃ (y : RV64_Arch_Model.Machine) (c : Bool) (cs : RV64_Arch_Model.Csr),
    (RV64_Arch_Model.try_step a).2 = if c then (RV64_Arch_Model.tick_pc y).setCsr cs else RV64_Arch_Model.tick_pc y := by
  unfold RV64_Arch_Model.try_step
  dsimp only
  exact ⟨_, _, _, rfl⟩

/-- After `try_step`, `nextPC` equals `pc` (`tick_pc` ends the step). -/
theorem try_step_pc (a : RV64_Arch_Model.Machine) : (RV64_Arch_Model.try_step a).2.nextPC = (RV64_Arch_Model.try_step a).2.pc := by
  obtain ⟨y, c, cs, h⟩ := try_step_shape a
  rw [h]
  cases c <;> rfl

theorem tick_clock_pc (a : RV64_Arch_Model.Machine) :
    (RV64_Arch_Model.tick_clock a).pc = a.pc ∧ (RV64_Arch_Model.tick_clock a).nextPC = a.nextPC := by
  unfold RV64_Arch_Model.tick_clock
  dsimp only
  split <;> exact ⟨rfl, rfl⟩

/-- **After a driver step, `nextPC` equals `pc`.** -/
theorem driverStep_pc (a : RV64_Arch_Model.Machine) (n : Nat) :
    (RV64_Arch_Model.driverStep a n).2.1.nextPC = (RV64_Arch_Model.driverStep a n).2.1.pc := by
  unfold RV64_Arch_Model.driverStep
  dsimp only
  split
  · rw [(tick_clock_pc _).1, (tick_clock_pc _).2]; exact try_step_pc a
  · exact try_step_pc a

/-- **The driver's tick count stays 0 or 1.** -/
theorem driverStep_cnt (a : RV64_Arch_Model.Machine) (n : Nat) (hn : n ≤ 1) : (RV64_Arch_Model.driverStep a n).2.2 ≤ 1 := by
  unfold RV64_Arch_Model.driverStep
  dsimp only
  split
  · exact Nat.zero_le _
  · rename_i h
    have : n + 1 ≠ 2 := fun e => h (by simp [e, RV64_Arch_Model.plat_insns_per_tick])
    show n + 1 ≤ 1
    omega

end LIFTRV64Sail.Fast_Arch_Proof
