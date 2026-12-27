/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the logging run (`lift_run64 log:commits:`)

`lift_run64 log:commits:<file>` runs the selected engine with `IsaEngine.logRun` (`LIFT/Engine.lean`), a structural
loop on its fuel that steps the engine one step at a time (`runStats s 1`) and writes each step's commit line.
`LIFT/EngineLog.lean` proves, for every engine with the contract, that whenever the logging run returns its view,
stop and steps left are the reference's loop's (`SoundWith.logRun_eq`). Here, for RV64:
- `selectEngine_logRun`: whatever engine `lift_run64 engine:<name>` selects, its logging run from the loaded image,
  whenever it returns, ends as `archRef`'s loop from `lift_run64`'s start, as its own run does
  (`selectEngine_run`): the same view, stop and steps left;
- `selectEngine_logRun_driver`: the same as `Sail_Bridge.driverRun` (the machine, the steps left, the stop), the loop
  of the theorems about Sail;
- `selectEngine_logRun_run`: the same as `Run.run` from the image's page table (`run_image_eq_driverRun`), the loop
  `lift_run64` runs without a log.
So a run with a commit log gives the verdict, steps and `minstret` a run without one gives, and Sail's result for it
follows (`Sail_Bridge.selectEngine_logRun_eq_sail_to_end_from_image64_class`, `Sail_Bridge/ClassCheck.lean`).

Sail-free: `.build-proj.sh` builds it (through `LIFTRV64Sail.Audit`, which gates its theorems).
-/
import LIFT.EngineLog
import LIFTRV64Sail.EngineSound

namespace LIFTRV64Sail

open LIFT LIFTRV

/-- **`lift_run64 engine:<name> log:commits:<file>` ends where the run ends**: whatever engine the selector returns,
its logging run from the loaded image, whenever it returns, has the view, stop and steps left of `archRef`'s loop from
`lift_run64`'s start, as its run does. -/
theorem selectEngine_logRun {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (emit : String → IO Unit) (n : Nat) (w : Void IO.RealWorld)
    (r : (b.σ × LIFT.Stop × Nat) × Counters) (w' : Void IO.RealWorld)
    (hr : b.engine.logRun emit (b.engine.load img tohost) n w = .ok r w') :
    (b.engine.view r.1.1, r.1.2) = archRef.runN n (Run.start img tohost, 0) ∧
      (b.engine.view r.1.1, r.1.2) =
        (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  have e : (b.engine.view r.1.1, r.1.2) = archRef.runN n (Run.start img tohost, 0) :=
    hs.logRun_load emit img tohost (hl img tohost) n w r w' hr
  exact ⟨e, by rw [e, (selectEngine_run h img tohost n).1]⟩

/-- **The logging run as the driver loop of the theorems about Sail**: whenever it returns, its machine, steps left and
stop are `Sail_Bridge.driverRun`'s from `lift_run64`'s start. -/
theorem selectEngine_logRun_driver {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (emit : String → IO Unit) (n : Nat) (w : Void IO.RealWorld)
    (r : (b.σ × LIFT.Stop × Nat) × Counters) (w' : Void IO.RealWorld)
    (hr : b.engine.logRun emit (b.engine.load img tohost) n w = .ok r w') :
    (b.engine.view r.1.1).1 = (Sail_Bridge.driverRun (Run.start img tohost) 0 n).1 ∧
      r.1.2.2 = (Sail_Bridge.driverRun (Run.start img tohost) 0 n).2.1 ∧
      toRunStop r.1.2.1 = (Sail_Bridge.driverRun (Run.start img tohost) 0 n).2.2 := by
  have e := (selectEngine_logRun h img tohost emit n w r w' hr).1
  obtain ⟨h1, h2, h3⟩ := archRef_runN n (Run.start img tohost) 0
  rw [← e] at h1 h2 h3
  exact ⟨h1, h2, h3⟩

/-- **The logging run as `lift_run64`'s loop without a log** (`Run.run` from the image's page table): whenever it
returns, its machine, steps left and stop are `Run.run`'s. -/
theorem selectEngine_logRun_run {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (emit : String → IO Unit) (n : Nat) (w : Void IO.RealWorld)
    (r : (b.σ × LIFT.Stop × Nat) × Counters) (w' : Void IO.RealWorld)
    (hr : b.engine.logRun emit (b.engine.load img tohost) n w = .ok r w') :
    (b.engine.view r.1.1).1 = (Run.run (Run.pagesOfImage img) (Run.start img tohost) 0 n).1 ∧
      r.1.2.2 = (Run.run (Run.pagesOfImage img) (Run.start img tohost) 0 n).2.1 ∧
      toRunStop r.1.2.1 = (Run.run (Run.pagesOfImage img) (Run.start img tohost) 0 n).2.2 := by
  rw [Sail_Bridge.run_image_eq_driverRun]
  exact selectEngine_logRun_driver h img tohost emit n w r w' hr

end LIFTRV64Sail
