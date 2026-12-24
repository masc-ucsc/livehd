/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the runner's page table holds the machine's memory

The program runner's loop (`Run.run`, the loop `lift_run64` runs) folds each retired store's bytes into a page table
and gives the machine the table's memory again (`Run.fold`). The facts are on `RV64_Arch_Model`'s side alone and Sail-free
(`Arch_Facts/`), for every step with no class: the page table (`Arch_Facts/Pages.lean`), the frame of an instruction
(`Arch_Facts/Frame.lean`, `execute_frame_all`), the frame of a step and the fold (`Arch_Facts/Fold.lean`,
`try_step_frame_all`, `fold_step_all`), and `Run.run` = `driverRun` (`run_eq_driverRun`). This module states them as
the bridge's run theorem over `Run.run` (`RunEnd.lean`) first used them, for an instruction under its side condition
(`execute_frame`) and for a step of the class (`try_step_frame`, `fold_step`); each follows from the fact for every
step.

Built by lake only: it imports the Sail model (through the class `StepOK64`).
-/
import LIFTRV64Sail.Sail_Bridge.StepRun
import LIFTRV64Sail.Arch_Facts.Fold

set_option linter.unusedVariables false

namespace LIFTRV64Sail.Sail_Bridge

variable {a : RV64_Arch_Model.Machine}

/-- An AMO's physical address: its `ReadWrite` translation's, and its write's after the fill. -/
theorem AmoAccOK.pa {x : BitVec 64} {w : Nat} (hs : AmoAccOK a x w) : ∃ pa,
    RV64_Arch_Model.xlatPA a x .ReadWrite = .Ok pa ∧
      RV64_Arch_Model.xlatPA (RV64_Arch_Model.xlatFill a x .ReadWrite) x .Write = .Ok pa := by
  obtain ⟨-, pa, hpa, -⟩ := hs
  exact ⟨pa, hpa, by simp only [RV64_Arch_Model.xlatPA, (translateAddr_rw_fill a x pa hpa).2]⟩

/-- **An instruction changes memory only at its bytes** (`inFoot`), under its side condition: `execute_frame_all`, for
every instruction. -/
theorem execute_frame {i : RV64_Arch_Model.Instr} (hs : ExecSide a i) :
    ∀ k, ¬ inFoot a i k → (RV64_Arch_Model.execute a i).2.mem k = a.mem k :=
  execute_frame_all a i

/-- **A step of the class changes memory only at the bytes the page-table fold writes** (`foldIn`: a retired store's,
SC's or AMO's, at its physical address on the machine after the fetch, as `Run.fold` computes it): `try_step_frame_all`,
for every step. -/
theorem try_step_frame (hdc : DecCov) {m : RV64_Arch_Model.Machine} (hpc : m.pc.getLsbD 0 = false)
    (hc : StepOK64 { m with minstret_increment := RV64_Arch_Model.should_inc_minstret m m.priv }) :
    ∀ k, ¬ foldIn m (RV64_Arch_Model.try_step m).1 k → (RV64_Arch_Model.try_step m).2.mem k = m.mem k :=
  try_step_frame_all m

/-- **The runner's page-table fold keeps the memory, for every step of the class**: from a table whose pages hold 4096
bytes and whose memory is the machine's, after a driver step of the class the fold gives the machine the step's
memory, and the table after the fold has 4096-byte pages and is the folded machine's memory: `fold_step_all`, for every
step. -/
theorem fold_step (hdc : DecCov) {pages : Std.HashMap Nat ByteArray} {m : RV64_Arch_Model.Machine} (cnt : Nat)
    (hp : LIFTRV64Sail.Run.PagesOK pages) (hi : LIFTRV64Sail.Run.memOfPages pages = m.mem)
    (hpc : m.pc.getLsbD 0 = false)
    (hc : StepOK64 { m with minstret_increment := RV64_Arch_Model.should_inc_minstret m m.priv }) :
    (∀ k, (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).2.mem k =
        (RV64_Arch_Model.driverStep m cnt).2.1.mem k) ∧
      LIFTRV64Sail.Run.PagesOK
        (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).1 ∧
      LIFTRV64Sail.Run.memOfPages
          (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).1 =
        (LIFTRV64Sail.Run.fold pages m (RV64_Arch_Model.driverStep m cnt).1 (RV64_Arch_Model.driverStep m cnt).2.1).2.mem := by
  obtain ⟨h1, h2, h3⟩ := fold_step_all cnt hp hi
  exact ⟨fun k => congrFun h1 k, h2, h3⟩

end LIFTRV64Sail.Sail_Bridge
