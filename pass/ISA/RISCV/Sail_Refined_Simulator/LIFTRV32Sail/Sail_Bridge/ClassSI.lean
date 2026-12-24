/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: runs with interrupts and fetch faults, to the program's end
(milestone M4: interrupts and fetch faults)

`Interrupt.lean` and `FetchFault.lean` proved two steps `RV32_Arch_Model` and Sail take alike (`StepAgree`): a step that
takes a pending interrupt (`StepIntr`) and a step whose fetch fails (`StepFetchFault`). This module takes them
into the run, engine and end-to-end theorems, next to ClassS.

- **The class** `StepSI`: a ClassS step (`StepS`: no pending interrupt, `FetchOK`, a ClassI, M, CSR or system
  instruction, its load or store `MemSideT`), or a `StepIntr` step, or a `StepFetchFault` step. `StepSI.agree`.
  Every ClassS step is one (`StepS.toStepSI`); a step that takes an interrupt or whose fetch fails leaves HTIF
  alone, so with HTIF running it is a step of the run (`StepIntr.toStepSIR`, `StepFetchFault.toStepSIR`).
- **The run** `ClassSIRun := RunOf StepSIR`, **the program's end** `ClassSIEnd := RunEndAny StepSIR StepSIE`, and
  the theorems, instances of the generic ones (`StepRunAny`, `StepEndAny`): `arch_eq_sail_on_classSI`, ...,
  `lift_eq_sail_to_end_from_image_classSI`, `lift_exit_eq_sail_to_end_classSI`. Every ClassS run is one
  (`ClassSRun.toClassSIRun`, `ClassSEnd.toClassSIEnd`), so these contain the ClassS theorems.

With them, a program driven by the timer or software interrupt (the CLINT's `mtimecmp` or `msip`, `mie`,
`mstatus.MIE`, a handler that reads `mcause` and returns with `mret`) steps inside the class, as long as it
has no compressed instruction and does not fetch from the ROM. That a given run is a `ClassSIRun` is a fact
about that run, which the theorems take as their hypothesis.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ClassS
import LIFTRV32Sail.Sail_Bridge.Interrupt
import LIFTRV32Sail.Sail_Bridge.FetchFault

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

section Step

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- **A ClassSI step of `RV32_Arch_Model`**: a ClassS step (`StepS`), a step that takes a pending interrupt
(`StepIntr`), or a step whose fetch fails (`StepFetchFault`). -/
def StepSI (a : RV32_Arch_Model.Machine) : Prop := StepS a ∨ StepIntr a ∨ StepFetchFault a

/-- A ClassS step is a ClassSI step. -/
theorem StepS.toStepSI (hs : StepS a) : StepSI a := Or.inl hs

/-- **`RV32_Arch_Model` and Sail agree on a ClassSI step**: `StepS.agree`, `StepIntr.agree` or `StepFetchFault.agree`. -/
theorem StepSI.agree (hs : StepSI a) (hinv : Inv a) : StepAgree a := by
  rcases hs with hs | hs | hs
  · exact hs.agree hinv
  · exact hs.agree
  · exact hs.agree hinv

/-- `RV32_Arch_Model`'s step on a ClassSI step. -/
theorem arch_try_step_classSI (hs : StepSI a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepNext a) :=
  (hs.agree hinv).arch

/-- **The step lemma for ClassSI.** Under `Rel`, on a ClassSI step, Sail's `try_step` succeeds (not waiting), its
state holds `RV32_Arch_Model`'s next machine (`stepNext a`: after a ClassS step, the trap of a pending interrupt, or the
trap of a fetch that fails), and the frame is kept. -/
theorem try_step_eq_classSI (h : Rel a s) (hs : StepSI a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepNext a) s' ∧ Frame s s' :=
  (hs.agree h.inv).sail s h n

/-- A ClassSI step after which HTIF still runs. -/
def StepSIR (a : RV32_Arch_Model.Machine) : Prop := StepSI a ∧ (stepNext a).htif.done = false

/-- A ClassSI step that ends the program: HTIF has signalled the end after it. -/
def StepSIE (a : RV32_Arch_Model.Machine) : Prop := StepSI a ∧ (stepNext a).htif.done = true

/-- A step that takes an interrupt, with HTIF running, is a step of the run: the trap leaves HTIF alone. -/
theorem StepIntr.toStepSIR (hs : StepIntr a) (hd : a.htif.done = false) : StepSIR a :=
  ⟨Or.inr (Or.inl hs), by rw [stepNext_intr hs, intrResult_htif hs]; exact hd⟩

/-- A step whose fetch fails, with HTIF running, is a step of the run: the trap leaves HTIF alone. -/
theorem StepFetchFault.toStepSIR (hs : StepFetchFault a) (hinv : Inv a) (hd : a.htif.done = false) : StepSIR a :=
  ⟨Or.inr (Or.inr hs), by rw [stepNext_fetchFault hs hinv, fetchFaultResult_htif hs hinv]; exact hd⟩

/-- ClassSI steps that keep HTIF running have what the run theorems use (`StepRunAny`). -/
theorem stepSIR_run : StepRunAny StepSIR where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ _ => hs.2

/-- A ClassSI step that ends the program has what the theorems to the end use (`StepEndAny`). -/
theorem stepSIE_end : StepEndAny StepSIE where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ => hs.2

end Step

/-! ## The run -/

/-- ClassSI steps on `RV32_Arch_Model`'s run, HTIF running throughout: each of its first `n` driver steps from `p` is a
`StepSI` step after which `done` is still false. A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassSIRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepSIR

/-- `RV32_Arch_Model`'s run to the program's end: `n` ClassSI steps with HTIF running, then one that sets HTIF's `done`. A
predicate on `RV32_Arch_Model` alone. -/
abbrev ClassSIEnd : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunEndAny StepSIR StepSIE

/-- A ClassS run is a ClassSI run (each `StepS` step is a `StepSI` step, the machine after it the same). -/
theorem ClassSRun.toClassSIRun {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassSRun n p) : ClassSIRun n p :=
  RunOf.mono (fun hs => ⟨hs.1.toStepSI, hs.2⟩) hc

/-- A ClassS run to the program's end is a ClassSI run to the program's end. -/
theorem ClassSEnd.toClassSIEnd {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassSEnd n p) : ClassSIEnd n p :=
  ⟨ClassSRun.toClassSIRun hc.1, fun q hq => ⟨(hc.2 q hq).1.toStepSI, (hc.2 q hq).2⟩⟩

/-- **`arch_eq_sail_on` ClassSI.** If each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is a ClassSI step
(a ClassS step, which retires, traps, is illegal or waits; or it takes a pending interrupt; or its fetch fails)
with HTIF still running after it, `Rel a s` holds and HTIF has not
signalled the end, then `n` iterations of Sail's loop from `s` and `n` driver steps of `RV32_Arch_Model` end in related
states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF still running. -/
theorem arch_eq_sail_on_classSI : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassSIRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_any stepSIR_run

/-- **Sail's `loop` on ClassSI steps.** -/
theorem sail_loop_on_classSI (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassSIRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_any stepSIR_run n hn a s h hd hc

/-- **Every engine with the contract equals Sail's model on ClassSI steps** (HTIF running):
`engine_eq_sail_on_any` for `StepSIR`. -/
theorem engine_eq_sail_on_classSI {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassSIRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_any stepSIR_run E hE n m hm k s h hd hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassSI steps** (HTIF running):
`lift_eq_sail_from_image_any` for `StepSIR`. -/
theorem lift_eq_sail_from_image_classSI {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSIRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_any stepSIR_run hsel img tohost heven n hc

/-! ## To the program's end -/

/-- **To the program's end, on ClassSI steps.** If `RV32_Arch_Model`'s run from `(a, i)` is `n` ClassSI steps with HTIF
running, then one that sets `done`, and `Rel a s` holds with HTIF running: Sail's state `s'` is related to
`RV32_Arch_Model`'s machine after the last step (with `done`), `RV32_Arch_Model`'s `n + 1` driver steps end in that machine after the
driver's last step, and Sail's generated loop, given any fuel beyond `n + 1`, ends in `s'`. -/
theorem arch_eq_sail_to_end_classSI (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassSIEnd n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a'), 0) else (stepNext a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' :=
  arch_eq_sail_to_end_any stepSIR_run stepSIE_end n a i k s h hd hc

/-- **Sail's own `loop` returns at the program's end** (ClassSI steps). -/
theorem sail_loop_to_end_classSI (n : Nat) (hn : n + 1 ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassSIEnd n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' :=
  sail_loop_to_end_any stepSIR_run stepSIE_end n hn a s h hd hc

/-- **Every engine with the contract runs to the program's end with Sail** (ClassSI steps). -/
theorem engine_eq_sail_to_end_classSI {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassSIEnd n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_any stepSIR_run stepSIE_end E hE n m hm k s h hd hc

/-- **From a program image, every engine with the contract runs to the program's end with Sail** (ClassSI
steps). -/
theorem engine_eq_sail_to_end_from_image_classSI {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSIEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_from_image_any stepSIR_run stepSIE_end E hE hl img tohost heven n hc

/-- **End to end, from a program image to the program's real end, with interrupts and fetch faults.** If
`RV32_Arch_Model`'s run from the loaded image is `n` ClassSI steps with HTIF running (each a ClassS step: it retires; or
traps on a misaligned or faulting load or store, EBREAK or ECALL and enters the trap handler as Sail does; or
is illegal and enters the trap with its bits in `mtval`; or is WFI, which Sail's platform counts as retired;
or it takes a pending interrupt, entering the trap handler with the interrupt's cause as Sail does; or its
fetch fails, entering the trap with the address in `mtval`), and then one that sets HTIF's `done`, there are `RV32_Arch_Model`'s machine `a'` after that
last step (`done`), its tick count `i'` and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence and its generated loop, from the oracle's start state with the whole RAM filled, end
  in `s'` for any fuel beyond `n + 1`, and Sail's own `loop ()` returns in `s'` (when `n + 1 ≤ 2 ^ 62`);
- `lift_run engine:<name>` (the engine the selector returns), given any fuel beyond `n + 1`, stops because HTIF
  signalled the end (`.done`) after the same `n + 1` steps, its view `a'` after the driver's last step (`a'`
  itself, or `tick_clock a'` on every second step: Sail's loop does not tick the clock after the end). -/
theorem lift_eq_sail_to_end_from_image_classSI {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSIEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  lift_eq_sail_to_end_from_image_any stepSIR_run stepSIE_end hsel img tohost heven n hc

/-- **`lift_run`'s verdict is Sail's** (ClassSI steps): Sail's own `loop ()` after the start sequence returns in a
state `s'` with `htif_done`; the selected engine stops with `.done` for any fuel beyond `n + 1`, with Sail's
`htif_exit_code` and `minstret`. -/
theorem lift_exit_eq_sail_to_end_classSI {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSIEnd n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret :=
  lift_exit_eq_sail_to_end_any stepSIR_run stepSIE_end hsel img tohost heven n hc

end LIFTRV32Sail.Sail_Bridge
