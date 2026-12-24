/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, milestone M2's theorem: every engine equals Sail's model on ClassI

Two results meet here:
- M2.3, `Fast_Engine.runN_view`: `n` steps of the simulator `Fast_Engine` are `RV32_Arch_Model`'s driver loop on the view,
  `Fast_Engine.archRunN`; M2.5 states that form for every engine, as its contract
  (`IsaEngine.SoundWith archRef`, `EngineSound.lean`);
- M2.4, `arch_eq_sail_on_classI`: on a ClassI run, `n` driver steps of `RV32_Arch_Model`, `archRunN`, and `n`
  iterations of Sail's loop end in states related by `Rel`. The loop is Sail's own generated
  `loop.while_0 n` (`Loop.lean`), which Sail's `loop` runs with fuel `2 ^ 62`.

The two runs of `RV32_Arch_Model` are written differently. `Fast_Engine.archRunN` stops early when HTIF reports the
end or a step is not modelled, and says why. `archRunN` iterates the driver step exactly `n` times.
On a ClassI run from a related state with HTIF running they agree (`archRunN_agree`): every
step is modelled, HTIF never reports the end, and `Fast_Engine.archRunN` runs out of fuel after all `n`
steps.

`engine_eq_sail_on_classI` then states the milestone once, for every RISC-V engine with the
contract: from a state whose view `Rel` relates to Sail's, if each of `RV32_Arch_Model`'s first `n` driver
steps is a ClassI step, `n` steps of the engine and `n` iterations of Sail's loop end in related
states. A new engine gets it by proving its contract; it needs no proof about Sail.
`fastEngine_eq_sail_on_classI` and `archEngine_eq_sail_on_classI` are its two instances, and
`fast_eq_sail_on_classI` (M2's statement, on `Fast_Engine.runN`) is the first one restated. Built by lake
(it imports Sail's model); gated in `Audit.lean`.

As in `Run.lean`, the two theorems are proved once for any steps with `StepRun` (each step `StepOK`,
HTIF still running after it: `archRunN_agree_run`, `engine_eq_sail_on_run`); the `StepSound` forms
(`archRunN_agree_of`, `engine_eq_sail_on_of`) are their instances, the ClassI ones are instances for
`StepI`, the widened class with M (`ClassIM.lean`) is another, and the class with device accesses
(`ClassIMD.lean`) one more. Both are proved once more generally, for steps that may retire or trap
(`StepRunAny`: `archRunN_agree_any`, `engine_eq_sail_on_any`); the `StepRun` forms are their instances,
statements unchanged, and the class with traps (`ClassIMT.lean`) is another.
-/
import LIFTRV32Sail.Sail_Bridge.Run
import LIFTRV32Sail.Fast_Arch_Proof.ArchFast
import LIFTRV32Sail.EngineSound

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {P : RV32_Arch_Model.Machine → Prop}

/-- On a run of `P` steps (`StepRunAny P`: each may retire or trap) from a state related to Sail's, with HTIF running,
`Fast_Engine.archRunN` runs all `n` driver steps (it stops for lack of fuel, with none left) and ends where
`archRunN` ends. -/
theorem archRunN_agree_any (hP : StepRunAny P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ p, archRunN n (a, i) = some p ∧ Fast_Engine.archRunN n (a, i) = (p, .fuel, 0)
  | 0, a, i, _, _, _, _ => ⟨(a, i), rfl, rfl⟩
  | n + 1, a, i, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, _, h1, _⟩ := loopBody_any hP h hs hd i 0
    have hdrv := arch_driverStep_agree (hP.ok hs h.inv) i
    have hd1 : (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, hP.done hs h.inv hd]
    generalize (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)) = p
      at h1 hdrv hd1
    obtain ⟨q, hq, hf⟩ := archRunN_agree_any hP n p.1 p.2 s1 h1 hd1 (hrest _ hdrv)
    refine ⟨q, ?_, ?_⟩
    · simp only [archRunN, hdrv, Option.bind_some]; exact hq
    · simp only [Fast_Engine.archRunN, hd, hdrv, Bool.false_eq_true, ite_false]; exact hf

/-- On a run of `P` steps (`StepRun P`) from a state related to Sail's, with HTIF running,
`Fast_Engine.archRunN` runs all `n` driver steps (it stops for lack of fuel, with none left) and ends where
`archRunN` ends. -/
theorem archRunN_agree_run (hP : StepRun P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ p, archRunN n (a, i) = some p ∧ Fast_Engine.archRunN n (a, i) = (p, .fuel, 0) :=
  archRunN_agree_any hP.toAny

/-- On a run of `P` steps (`StepSound P`) from a state related to Sail's, with HTIF running,
`Fast_Engine.archRunN` runs all `n` driver steps (it stops for lack of fuel, with none left) and ends where
`archRunN` ends. -/
theorem archRunN_agree_of (hP : StepSound P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ p, archRunN n (a, i) = some p ∧ Fast_Engine.archRunN n (a, i) = (p, .fuel, 0) :=
  archRunN_agree_run hP.run

/-- On a ClassI run from a state related to Sail's, with HTIF running, `Fast_Engine.archRunN` runs all `n`
driver steps (it stops for lack of fuel, with none left) and ends where `archRunN` ends. -/
theorem archRunN_agree : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIRun n (a, i) →
    ∃ p, archRunN n (a, i) = some p ∧ Fast_Engine.archRunN n (a, i) = (p, .fuel, 0) :=
  fun n a i s h hd hc => archRunN_agree_of stepI_sound n a i s h hd hc.runOf

/-- **An engine with the contract equals Sail's model on any steps with `StepRunAny`** (each may retire
or trap). Let `E` be a
RISC-V engine with the contract (`E.SoundWith archRef Inv`), and `m` a state of it with the
invariant, whose view `Rel` relates to Sail's state `s`, with HTIF still running. If each of
`RV32_Arch_Model`'s first `n` driver steps from that view is a `P` step, then `n` iterations of Sail's loop
from `s` end in a state `s'` related to the view of `n` steps of `E`, with the same tick count,
Sail's step number unchanged and the frame kept; and `E` ran all `n` steps. -/
theorem engine_eq_sail_on_any (hP : StepRunAny P) {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : RunOf P n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) := by
  obtain ⟨p, hp, hf⟩ := archRunN_agree_any hP n (E.view m).1 (E.view m).2 s h hd hc
  obtain ⟨a', i', s', hrun, hsail, h', hfr, _⟩ :=
    arch_eq_sail_on_any hP n (E.view m).1 (E.view m).2 k s h hd hc
  have hf' : Fast_Engine.archRunN n (E.view m) = (p, .fuel, 0) := hf
  have hv := (hE.run m hm n).2
  rw [archRef_runN, hf'] at hv
  have hpa : p = (a', i') := Option.some.inj (hp.symm.trans hrun)
  obtain ⟨h1, h2⟩ := Prod.mk.inj hv
  refine ⟨s', ?_, ?_, hfr, h2⟩
  · rw [h1, hpa]; exact hsail
  · rw [h1, hpa]; exact h'

/-- **An engine with the contract equals Sail's model on any steps with `StepRun`.** Let `E` be a
RISC-V engine with the contract (`E.SoundWith archRef Inv`), and `m` a state of it with the
invariant, whose view `Rel` relates to Sail's state `s`, with HTIF still running. If each of
`RV32_Arch_Model`'s first `n` driver steps from that view is a `P` step, then `n` iterations of Sail's loop
from `s` end in a state `s'` related to the view of `n` steps of `E`, with the same tick count,
Sail's step number unchanged and the frame kept; and `E` ran all `n` steps. -/
theorem engine_eq_sail_on_run (hP : StepRun P) {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : RunOf P n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_any hP.toAny E hE n m hm k s h hd hc

/-- **An engine with the contract equals Sail's model on any steps with `StepSound`.** Let `E` be a
RISC-V engine with the contract (`E.SoundWith archRef Inv`), and `m` a state of it with the
invariant, whose view `Rel` relates to Sail's state `s`, with HTIF still running. If each of
`RV32_Arch_Model`'s first `n` driver steps from that view is a `P` step, then `n` iterations of Sail's loop
from `s` end in a state `s'` related to the view of `n` steps of `E`, with the same tick count,
Sail's step number unchanged and the frame kept; and `E` ran all `n` steps. -/
theorem engine_eq_sail_on_of (hP : StepSound P) {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : RunOf P n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_run hP.run E hE n m hm k s h hd hc

/-- **Milestone M2, for every engine: an engine with the contract equals Sail's model on ClassI.**
Let `E` be a RISC-V engine with the contract (`E.SoundWith archRef Inv`), and `m` a state of it with
the invariant, whose view `Rel` relates to Sail's state `s`, with HTIF still running. If each of
`RV32_Arch_Model`'s first `n` driver steps from that view is a ClassI step, then `n` iterations of Sail's loop
from `s` end in a state `s'` related to the view of `n` steps of `E`, with the same tick count,
Sail's step number unchanged and the frame kept; and `E` ran all `n` steps. -/
theorem engine_eq_sail_on_classI {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassIRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_of stepI_sound E hE n m hm k s h hd hc.runOf

/-- The instance for the engine `fast` (what `lift_run` runs by default). -/
theorem fastEngine_eq_sail_on_classI (n : Nat) (m : Fast_Engine.M) (hm : Fast_Arch_Proof.Inv m) (k : Nat) (s : St)
    (h : Rel (Fast_Engine.view m).1 s) (hd : (Fast_Engine.view m).1.htif.done = false)
    (hc : ClassIRun n (Fast_Engine.view m)) :
    ∃ s', loop.while_0 n ((Fast_Engine.view m).2, k) s =
        EStateM.Result.ok ((Fast_Engine.view (fastEngine.run m n).1).2, k) s' ∧
      Rel (Fast_Engine.view (fastEngine.run m n).1).1 s' ∧ Frame s s' ∧ (fastEngine.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_classI fastEngine fastEngine_sound n m hm k s h hd hc

/-- The instance for the engine `arch` (`lift_run engine:arch`): its state is the page table of the bytes
written and `RV32_Arch_Model`'s machine, seen through `archView`, with no invariant. -/
theorem archEngine_eq_sail_on_classI (n : Nat) (a : ArchState) (k : Nat) (s : St)
    (h : Rel (archView a).1 s) (hd : (archView a).1.htif.done = false) (hc : ClassIRun n (archView a)) :
    ∃ s', loop.while_0 n ((archView a).2, k) s = EStateM.Result.ok ((archView (archEngine.run a n).1).2, k) s' ∧
      Rel (archView (archEngine.run a n).1).1 s' ∧ Frame s s' ∧ (archEngine.run a n).2 = (.fuel, 0) :=
  engine_eq_sail_on_classI archEngine archEngine_sound n a trivial k s h hd hc

/-- **Milestone M2: `Fast_Engine` equals Sail's model on ClassI** (the statement of M2, on `Fast_Engine.runN`):
`engine_eq_sail_on_classI` for the engine `fast`, whose run is `Fast_Engine.runN`. Let `m` be a state of the
simulator `Fast_Engine` (with its invariant) whose view `Rel` relates to Sail's state `s`, with HTIF still
running. If each of `RV32_Arch_Model`'s first `n` driver steps from that view is a ClassI step, then `n`
iterations of Sail's loop from `s` end in a state `s'` related to the view of `n` steps of `Fast_Engine`,
with the same tick count, Sail's step number unchanged and the frame kept; and `Fast_Engine` ran all `n`
steps. -/
theorem fast_eq_sail_on_classI (n : Nat) (m : Fast_Engine.M) (hm : Fast_Arch_Proof.Inv m) (k : Nat) (s : St)
    (h : Rel (Fast_Engine.view m).1 s) (hd : (Fast_Engine.view m).1.htif.done = false)
    (hc : ClassIRun n (Fast_Engine.view m)) :
    ∃ s', loop.while_0 n ((Fast_Engine.view m).2, k) s = EStateM.Result.ok ((Fast_Engine.view (Fast_Engine.runN n m).1).2, k) s' ∧
      Rel (Fast_Engine.view (Fast_Engine.runN n m).1).1 s' ∧ Frame s s' ∧ (Fast_Engine.runN n m).2 = (.fuel, 0) := by
  have := fastEngine_eq_sail_on_classI n m hm k s h hd hc
  rwa [fastEngine_run] at this

end LIFTRV32Sail.Sail_Bridge
