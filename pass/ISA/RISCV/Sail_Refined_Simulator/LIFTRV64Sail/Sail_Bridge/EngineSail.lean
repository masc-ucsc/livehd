/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: every engine with the contract runs as Sail to the program's end

`engine_eq_sail_to_end_from_image64`: for any RV64 engine with LIFT's contract against `archRef` (`EngineSound.lean`:
its run, seen through its view, is `RV64_Arch_Model`'s driver loop from `lift_run64`'s start), loaded from a program image
whose entry is even with the engine's invariant: if the engine's run ends with HTIF's `done` within `n ≤ 2 ^ 62` steps
and the reference run's steps before the end are in the class (`RunOK`, a predicate on `RV64_Arch_Model`'s run alone), then
Sail's own start sequence followed by its own `loop ()`, from the oracle's start state with the whole RAM filled
(`startState img ramKiB`), returns in a state whose `htif_done` is true and whose `htif_exit_code` is the engine's exit
code. It is `lift_eq_sail_to_end_from_image64` (`EndToEnd.lean`) through the contract (`SoundWith.run_load`) and
`archRef_runN` (the reference loop is `driverRun`). No engine is proved again: the instances for `fast`
(`fast_eq_sail_to_end_from_image64`), `generated` (`generated_eq_sail_to_end_from_image64`), `arch`
(`arch_eq_sail_to_end_from_image64`) and every engine the knobs compose (`knob_eq_sail_to_end_from_image64`: `fast`,
`generated`, `fast+cache`, `generated+cache`, `fast+block`, `generated+block`) only give the contract and the
invariant of the loaded state. `selectEngine_eq_sail_to_end_from_image64` is the same for whatever engine
`lift_run64 engine:<name>` selects (`selectEngine_sound`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.EndToEnd
import LIFTRV64Sail.EngineSound

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions LIFT

/-- **Every RV64 engine with the contract runs as Sail to the program's end.** -/
theorem engine_eq_sail_to_end_from_image64 {σ : Type} (E : IsaEngine RefState σ) (Inv : σ → Prop)
    (hE : E.SoundWith archRef Inv) (img : HDLProof.Run.Image) (tohost : Option Nat) (hl : Inv (E.load img tohost))
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (E.run (E.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (E.view (E.run (E.load img tohost) n).1).1.htif.exit_code := by
  have hrun := hE.run_load img tohost hl n
  have hstart : archRef.start img tohost = (LIFTRV64Sail.Run.start img tohost, 0) := rfl
  rw [hstart] at hrun
  have hd' : (archRef.runN n (LIFTRV64Sail.Run.start img tohost, 0)).2.1 = .done := by
    rw [← hrun]; exact hd
  obtain ⟨hdd, hm⟩ := archRef_runN_done n _ 0 hd'
  obtain ⟨s', h1, h2, h3⟩ := lift_eq_sail_to_end_from_image64 img tohost heven n hn hr hdd
  refine ⟨s', h1, h2, ?_⟩
  rw [h3, hm, ← hrun]

/-- **`fast` runs as Sail to the program's end.** -/
theorem fast_eq_sail_to_end_from_image64 (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (fastEngine.run (fastEngine.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code =
        some (fastEngine.view (fastEngine.run (fastEngine.load img tohost) n).1).1.htif.exit_code :=
  engine_eq_sail_to_end_from_image64 fastEngine _ fastEngine_sound img tohost (fastEngine_load_inv img tohost) heven n
    hn hr hd

/-- **`generated` runs as Sail to the program's end.** -/
theorem generated_eq_sail_to_end_from_image64 (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (generatedEngine.run (generatedEngine.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code =
        some (generatedEngine.view (generatedEngine.run (generatedEngine.load img tohost) n).1).1.htif.exit_code :=
  engine_eq_sail_to_end_from_image64 generatedEngine _ generatedEngine_sound img tohost
    (generatedEngine_load_inv img tohost) heven n hn hr hd

/-- **`arch` runs as Sail to the program's end.** -/
theorem arch_eq_sail_to_end_from_image64 (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (archEngine.run (archEngine.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code =
        some (archEngine.view (archEngine.run (archEngine.load img tohost) n).1).1.htif.exit_code :=
  engine_eq_sail_to_end_from_image64 archEngine _ archEngine_sound img tohost (archEngine_load_inv {} img tohost) heven
    n hn hr hd

/-- **Every engine the knobs compose runs as Sail to the program's end**: `fast`, `generated`, `fast+cache`,
`generated+cache`, `fast+block` and `generated+block` (`knobEngine_sound`, `knobEngine_load_inv`). -/
theorem knob_eq_sail_to_end_from_image64 (kn : Knobs) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : ((knobEngine kn).run ((knobEngine kn).load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code =
        some ((knobEngine kn).view ((knobEngine kn).run ((knobEngine kn).load img tohost) n).1).1.htif.exit_code :=
  engine_eq_sail_to_end_from_image64 (knobEngine kn) _ (knobEngine_sound kn) img tohost (knobEngine_load_inv kn img tohost)
    heven n hn hr hd

/-- **Whatever engine `lift_run64 engine:<name>` selects runs as Sail to the program's end** (`selectEngine_sound`:
`arch` or a knob engine, by any knob spelling). -/
theorem selectEngine_eq_sail_to_end_from_image64 {name : String} {b : AnyEngine RefState}
    (h : selectEngine name = .ok b) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (heven : img.entry % 2 = 0) (n : Nat) (hn : n ≤ 2 ^ 62) (hr : RunOK n (LIFTRV64Sail.Run.start img tohost) 0)
    (hd : (b.engine.run (b.engine.load img tohost) n).2.1 = .done) :
    ∃ s', (LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ())
          (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) = .ok () s' ∧
      s'.regs.get? .htif_done = some true ∧
      s'.regs.get? .htif_exit_code = some (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1.htif.exit_code := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  exact engine_eq_sail_to_end_from_image64 b.engine Inv hs img tohost (hl img tohost) heven n hn hr hd

end LIFTRV64Sail.Sail_Bridge
