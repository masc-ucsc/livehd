/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: from a program image, every engine equals Sail's model on ClassI

The end-to-end theorem. It joins three results:
- the loader (`Fast_Arch_Proof/Loader.lean`, `selectEngine_loaded`): every engine `lift_run` can select loads
  the image into a state with its invariant, whose view is `archStart img tohost` (`RV32_Arch_Model.init` on
  the image's memory);
- the start (`OracleStart.lean`, `oracle_start_rel`): Sail's start sequence, run on the oracle's start
  state with the whole RAM filled, ends in a state related to `archStart img tohost` by `Rel`;
- the run (`FastSail.lean`, `engine_eq_sail_on_classI`): from related states, `n` ClassI steps of an
  engine and `n` iterations of Sail's generated loop end in related states.

`engine_eq_sail_from_image` states it for any engine with the contract; `lift_eq_sail_from_image`
for the engine `lift_run engine:<name>` selects. The assumptions left:
- the image's entry is even (a fact about the image; every riscv-test's is);
- each of `RV32_Arch_Model`'s first `n` driver steps from the start is a ClassI step (`ClassIRun`, a predicate
  on `RV32_Arch_Model`'s run alone);
- Sail's start state is the oracle's with the whole RAM filled (`fill` = `ramKiB`; the default fill
  is 64 KiB, see `OracleStart.lean`);
- for Sail's own `loop`: `n ≤ 2 ^ 62`, its fuel.
Beyond these, the trust base: Lean's kernel, compiler and runtime, and Sail's Lean backend with
LiveHD's two patches.

Both are proved once for any steps with `StepRun` (`engine_eq_sail_from_image_run`,
`lift_eq_sail_from_image_run`, on `RunOf P`); the `StepSound` forms (`…_of`) are their instances, the
ClassI theorems are instances for `StepI`, the widened class with M (`ClassIM.lean`) is another, and
the class with device accesses (`ClassIMD.lean`) one more. Both are proved once more generally, for
steps that may retire or trap (`StepRunAny`: `engine_eq_sail_from_image_any`,
`lift_eq_sail_from_image_any`); the `StepRun` forms are their instances, statements unchanged, and the
class with traps (`ClassIMT.lean`) is another. The theorem to the program's end (HTIF's `done`) is in
`RunEnd.lean`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.FastSail
import LIFTRV32Sail.Sail_Bridge.OracleStart

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

variable {P : RV32_Arch_Model.Machine → Prop}

/-- **From a program image, an engine with the contract equals Sail's model on any steps with
`StepRunAny`** (each may retire or trap). Let `E` be an engine with the contract whose loaded state
has its invariant. Load the image (entry even, HTIF at `tohost`). If each of `RV32_Arch_Model`'s first `n` driver
steps from `archStart img tohost` is a `P` step, then:
- Sail's start sequence followed by `n` iterations of its generated loop, from the oracle's start
  state with the whole RAM filled, succeeds and ends in a state `s'` related by `Rel` to the view of
  `n` steps of `E` from the loaded image, with the same tick count;
- `E` ran all `n` steps;
- Sail's own `loop`, after the start sequence, passes through `s'` and goes on with the rest of its
  fuel, when `n ≤ 2 ^ 62`. -/
theorem engine_eq_sail_from_image_any (hP : StepRunAny P) {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunOf P n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((E.view (E.run (E.load img tohost) n).1).2, 0) s' ∧
      Rel (E.view (E.run (E.load img tohost) n).1).1 s' ∧
      (E.run (E.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((E.view (E.run (E.load img tohost) n).1).2, 0) >>= fun _ => pure ()) s') := by
  obtain ⟨s1, hstart, hrel⟩ := oracle_start_rel img tohost heven
  have hv : E.view (E.load img tohost) = archStart img tohost := hE.load img tohost
  have hd : (E.view (E.load img tohost)).1.htif.done = false := by rw [hv]; rfl
  obtain ⟨s', hloop, hrel', -, hfuel⟩ := engine_eq_sail_on_any hP E hE n (E.load img tohost) (hl img tohost) 0 s1
    (by rw [hv]; exact hrel) hd (by rw [hv]; exact hc)
  have h0 : (E.view (E.load img tohost)).2 = 0 := by rw [hv]; rfl
  rw [h0] at hloop
  refine ⟨s', ?_, hrel', hfuel, fun hn => ?_⟩
  · rw [bind_of hstart]
    exact hloop
  · rw [loop_prefix n hn, bind_of hstart, bind_of hloop]

/-- **From a program image, an engine with the contract equals Sail's model on any steps with
`StepRun`.** Let `E` be an engine with the contract whose loaded state has its invariant. Load the
image (entry even, HTIF at `tohost`). If each of `RV32_Arch_Model`'s first `n` driver steps from
`archStart img tohost` is a `P` step, then:
- Sail's start sequence followed by `n` iterations of its generated loop, from the oracle's start
  state with the whole RAM filled, succeeds and ends in a state `s'` related by `Rel` to the view of
  `n` steps of `E` from the loaded image, with the same tick count;
- `E` ran all `n` steps;
- Sail's own `loop`, after the start sequence, passes through `s'` and goes on with the rest of its
  fuel, when `n ≤ 2 ^ 62`. -/
theorem engine_eq_sail_from_image_run (hP : StepRun P) {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunOf P n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((E.view (E.run (E.load img tohost) n).1).2, 0) s' ∧
      Rel (E.view (E.run (E.load img tohost) n).1).1 s' ∧
      (E.run (E.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((E.view (E.run (E.load img tohost) n).1).2, 0) >>= fun _ => pure ()) s') :=
  engine_eq_sail_from_image_any hP.toAny E hE hl img tohost heven n hc

/-- **From a program image, an engine with the contract equals Sail's model on any steps with
`StepSound`.** Let `E` be an engine with the contract whose loaded state has its invariant. Load the
image (entry even, HTIF at `tohost`). If each of `RV32_Arch_Model`'s first `n` driver steps from
`archStart img tohost` is a `P` step, then:
- Sail's start sequence followed by `n` iterations of its generated loop, from the oracle's start
  state with the whole RAM filled, succeeds and ends in a state `s'` related by `Rel` to the view of
  `n` steps of `E` from the loaded image, with the same tick count;
- `E` ran all `n` steps;
- Sail's own `loop`, after the start sequence, passes through `s'` and goes on with the rest of its
  fuel, when `n ≤ 2 ^ 62`. -/
theorem engine_eq_sail_from_image_of (hP : StepSound P) {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunOf P n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((E.view (E.run (E.load img tohost) n).1).2, 0) s' ∧
      Rel (E.view (E.run (E.load img tohost) n).1).1 s' ∧
      (E.run (E.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((E.view (E.run (E.load img tohost) n).1).2, 0) >>= fun _ => pure ()) s') :=
  engine_eq_sail_from_image_run hP.run E hE hl img tohost heven n hc

/-- **From a program image, an engine with the contract equals Sail's model on ClassI.** Let `E`
be an engine with the contract whose loaded state has its invariant. Load the image (entry even,
HTIF at `tohost`). If each of `RV32_Arch_Model`'s first `n` driver steps from `archStart img tohost` is a ClassI
step, then:
- Sail's start sequence followed by `n` iterations of its generated loop, from the oracle's start
  state with the whole RAM filled, succeeds and ends in a state `s'` related by `Rel` to the view of
  `n` steps of `E` from the loaded image, with the same tick count;
- `E` ran all `n` steps;
- Sail's own `loop`, after the start sequence, passes through `s'` and goes on with the rest of its
  fuel, when `n ≤ 2 ^ 62`. -/
theorem engine_eq_sail_from_image {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((E.view (E.run (E.load img tohost) n).1).2, 0) s' ∧
      Rel (E.view (E.run (E.load img tohost) n).1).1 s' ∧
      (E.run (E.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((E.view (E.run (E.load img tohost) n).1).2, 0) >>= fun _ => pure ()) s') :=
  engine_eq_sail_from_image_of stepI_sound E hE hl img tohost heven n hc.runOf

/-- **`lift_run engine:<name>` from a program image equals Sail's model on any steps with
`StepRunAny`** (each may retire or trap): the engine the selector returns, loaded from the image, and
Sail's start sequence followed by its generated loop end in related states after `n` `P` steps
(`engine_eq_sail_from_image_any` for the selected engine; the loader's assumption is discharged,
`selectEngine_loaded`). -/
theorem lift_eq_sail_from_image_any (hP : StepRunAny P) {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunOf P n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_loaded hsel
  exact engine_eq_sail_from_image_any hP b.engine hs hl img tohost heven n hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on any steps with
`StepRun`**: the engine the selector returns, loaded from the image, and Sail's start sequence
followed by its generated loop end in related states after `n` `P` steps
(`engine_eq_sail_from_image_run` for the selected engine; the loader's assumption is discharged,
`selectEngine_loaded`). -/
theorem lift_eq_sail_from_image_run (hP : StepRun P) {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunOf P n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_any hP.toAny hsel img tohost heven n hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on any steps with
`StepSound`**: the engine the selector returns, loaded from the image, and Sail's start sequence
followed by its generated loop end in related states after `n` `P` steps
(`engine_eq_sail_from_image_of` for the selected engine; the loader's assumption is discharged,
`selectEngine_loaded`). -/
theorem lift_eq_sail_from_image_of (hP : StepSound P) {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunOf P n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_run hP.run hsel img tohost heven n hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassI**: the engine the
selector returns, loaded from the image, and Sail's start sequence followed by its generated loop
end in related states after `n` ClassI steps (`engine_eq_sail_from_image` for the selected engine;
the loader's assumption is discharged, `selectEngine_loaded`). -/
theorem lift_eq_sail_from_image {name : String} {b : AnyEngine RefState} (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_of stepI_sound hsel img tohost heven n hc.runOf

end LIFTRV32Sail.Sail_Bridge
