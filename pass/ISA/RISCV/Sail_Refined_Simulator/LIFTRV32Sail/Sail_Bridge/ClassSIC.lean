/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: runs with compressed instructions, to the program's end (milestone M4: C)

`StepCmp.lean` proved that `RV32_Arch_Model` and Sail take every compressed step alike (`StepC.agree`): a compressed
parcel fetched from RAM with C on, whose base instruction's load or store is in RAM, at a device register,
misaligned or faulting. This module takes it into the run, engine and end-to-end theorems, next to ClassSI.

- **The class** `StepSIC`: a ClassSI step (`StepSI`: ClassS, a pending interrupt, a fetch that fails) or a
  compressed step (`StepC`). `StepSIC.agree`. Every ClassSI step is one (`StepSI.toStepSIC`).
- **The run** `ClassSICRun := RunOf StepSICR`, **the program's end** `ClassSICEnd := RunEndAny StepSICR
  StepSICE`, and the theorems, instances of the generic ones (`StepRunAny`, `StepEndAny`):
  `arch_eq_sail_on_classSIC`, ..., `lift_eq_sail_to_end_from_image_classSIC`,
  `lift_exit_eq_sail_to_end_classSIC`. Every ClassSI run is one (`ClassSIRun.toClassSICRun`,
  `ClassSIEnd.toClassSICEnd`), so these contain the ClassSI theorems.

With them, a program with compressed instructions steps inside the class (the oracle's `traps` self-test
among them: it runs `C_ILLEGAL`), as long as it does not fetch from the ROM and does not run a compressed
parcel with C off (`ClassCOff.lean` adds that step). That a given run is a `ClassSICRun` is a fact about that run, which the theorems take as
their hypothesis.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ClassSI
import LIFTRV32Sail.Sail_Bridge.StepCmp

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

section Step

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- **A ClassSIC step of `RV32_Arch_Model`**: a ClassSI step (`StepSI`) or a compressed step (`StepC`). -/
def StepSIC (a : RV32_Arch_Model.Machine) : Prop := StepSI a ∨ StepC a

/-- A ClassSI step is a ClassSIC step. -/
theorem StepSI.toStepSIC (hs : StepSI a) : StepSIC a := Or.inl hs

/-- **`RV32_Arch_Model` and Sail agree on a ClassSIC step**: `StepSI.agree` or `StepC.agree`. -/
theorem StepSIC.agree (hs : StepSIC a) (hinv : Inv a) : StepAgree a := by
  rcases hs with hs | hs
  · exact hs.agree hinv
  · exact hs.agree hinv

/-- `RV32_Arch_Model`'s step on a ClassSIC step. -/
theorem arch_try_step_classSIC (hs : StepSIC a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepNext a) :=
  (hs.agree hinv).arch

/-- **The step lemma for ClassSIC.** Under `Rel`, on a ClassSIC step, Sail's `try_step` succeeds (not waiting),
its state holds `RV32_Arch_Model`'s next machine (`stepNext a`), and the frame is kept. -/
theorem try_step_eq_classSIC (h : Rel a s) (hs : StepSIC a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepNext a) s' ∧ Frame s s' :=
  (hs.agree h.inv).sail s h n

/-- A ClassSIC step after which HTIF still runs. -/
def StepSICR (a : RV32_Arch_Model.Machine) : Prop := StepSIC a ∧ (stepNext a).htif.done = false

/-- A ClassSIC step that ends the program: HTIF has signalled the end after it. -/
def StepSICE (a : RV32_Arch_Model.Machine) : Prop := StepSIC a ∧ (stepNext a).htif.done = true

/-- ClassSIC steps that keep HTIF running have what the run theorems use (`StepRunAny`). -/
theorem stepSICR_run : StepRunAny StepSICR where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ _ => hs.2

/-- A ClassSIC step that ends the program has what the theorems to the end use (`StepEndAny`). -/
theorem stepSICE_end : StepEndAny StepSICE where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ => hs.2

end Step

/-! ## The run -/

/-- ClassSIC steps on `RV32_Arch_Model`'s run, HTIF running throughout: each of its first `n` driver steps from `p` is a
`StepSIC` step after which `done` is still false. A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassSICRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepSICR

/-- `RV32_Arch_Model`'s run to the program's end: `n` ClassSIC steps with HTIF running, then one that sets HTIF's `done`.
A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassSICEnd : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunEndAny StepSICR StepSICE

/-- A ClassSI run is a ClassSIC run (each `StepSI` step is a `StepSIC` step, the machine after it the same). -/
theorem ClassSIRun.toClassSICRun {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassSIRun n p) : ClassSICRun n p :=
  RunOf.mono (fun hs => ⟨hs.1.toStepSIC, hs.2⟩) hc

/-- A ClassSI run to the program's end is a ClassSIC run to the program's end. -/
theorem ClassSIEnd.toClassSICEnd {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassSIEnd n p) : ClassSICEnd n p :=
  ⟨ClassSIRun.toClassSICRun hc.1, fun q hq => ⟨(hc.2 q hq).1.toStepSIC, (hc.2 q hq).2⟩⟩

/-- **`arch_eq_sail_on` ClassSIC.** If each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is a ClassSIC step
(a ClassSI step, or a compressed instruction, which retires, traps or is illegal)
with HTIF still running after it, `Rel a s` holds and HTIF has not
signalled the end, then `n` iterations of Sail's loop from `s` and `n` driver steps of `RV32_Arch_Model` end in related
states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF still running. -/
theorem arch_eq_sail_on_classSIC : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassSICRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_any stepSICR_run

/-- **Sail's `loop` on ClassSIC steps.** -/
theorem sail_loop_on_classSIC (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassSICRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_any stepSICR_run n hn a s h hd hc

/-- **Every engine with the contract equals Sail's model on ClassSIC steps** (HTIF running):
`engine_eq_sail_on_any` for `StepSICR`. -/
theorem engine_eq_sail_on_classSIC {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassSICRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_any stepSICR_run E hE n m hm k s h hd hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassSIC steps** (HTIF running):
`lift_eq_sail_from_image_any` for `StepSICR`. -/
theorem lift_eq_sail_from_image_classSIC {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSICRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_any stepSICR_run hsel img tohost heven n hc

/-! ## To the program's end -/

/-- **To the program's end, on ClassSIC steps.** If `RV32_Arch_Model`'s run from `(a, i)` is `n` ClassSIC steps with HTIF
running, then one that sets `done`, and `Rel a s` holds with HTIF running: Sail's state `s'` is related to
`RV32_Arch_Model`'s machine after the last step (with `done`), `RV32_Arch_Model`'s `n + 1` driver steps end in that machine after the
driver's last step, and Sail's generated loop, given any fuel beyond `n + 1`, ends in `s'`. -/
theorem arch_eq_sail_to_end_classSIC (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassSICEnd n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a'), 0) else (stepNext a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' :=
  arch_eq_sail_to_end_any stepSICR_run stepSICE_end n a i k s h hd hc

/-- **Sail's own `loop` returns at the program's end** (ClassSIC steps). -/
theorem sail_loop_to_end_classSIC (n : Nat) (hn : n + 1 ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassSICEnd n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' :=
  sail_loop_to_end_any stepSICR_run stepSICE_end n hn a s h hd hc

/-- **Every engine with the contract runs to the program's end with Sail** (ClassSIC steps). -/
theorem engine_eq_sail_to_end_classSIC {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassSICEnd n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_any stepSICR_run stepSICE_end E hE n m hm k s h hd hc

/-- **From a program image, every engine with the contract runs to the program's end with Sail** (ClassSIC
steps). -/
theorem engine_eq_sail_to_end_from_image_classSIC {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSICEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_from_image_any stepSICR_run stepSICE_end E hE hl img tohost heven n hc

/-- **End to end, from a program image to the program's real end, with compressed instructions.** If
`RV32_Arch_Model`'s run from the loaded image is `n` ClassSIC steps with HTIF running (each a ClassS step: it retires; or
traps on a misaligned or faulting load or store, EBREAK or ECALL and enters the trap handler as Sail does; or
is illegal and enters the trap with its bits in `mtval`; or is WFI, which Sail's platform counts as retired;
or it takes a pending interrupt, entering the trap handler with the interrupt's cause as Sail does; or its
fetch fails, entering the trap with the address in `mtval`; or it runs a compressed instruction, which
retires with `nextPC` its next parcel or its target, traps (C.LW, C.SW, C.LWSP, C.SWSP misaligned or
faulting, C.EBREAK) or is illegal (`C_ILLEGAL`, the parcel in `mtval`)), and then one that sets HTIF's `done`, there are `RV32_Arch_Model`'s machine `a'` after that
last step (`done`), its tick count `i'` and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence and its generated loop, from the oracle's start state with the whole RAM filled, end
  in `s'` for any fuel beyond `n + 1`, and Sail's own `loop ()` returns in `s'` (when `n + 1 ≤ 2 ^ 62`);
- `lift_run engine:<name>` (the engine the selector returns), given any fuel beyond `n + 1`, stops because HTIF
  signalled the end (`.done`) after the same `n + 1` steps, its view `a'` after the driver's last step (`a'`
  itself, or `tick_clock a'` on every second step: Sail's loop does not tick the clock after the end). -/
theorem lift_eq_sail_to_end_from_image_classSIC {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSICEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  lift_eq_sail_to_end_from_image_any stepSICR_run stepSICE_end hsel img tohost heven n hc

/-- **`lift_run`'s verdict is Sail's** (ClassSIC steps): Sail's own `loop ()` after the start sequence returns in a
state `s'` with `htif_done`; the selected engine stops with `.done` for any fuel beyond `n + 1`, with Sail's
`htif_exit_code` and `minstret`. -/
theorem lift_exit_eq_sail_to_end_classSIC {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSICEnd n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret :=
  lift_exit_eq_sail_to_end_any stepSICR_run stepSICE_end hsel img tohost heven n hc

end LIFTRV32Sail.Sail_Bridge
