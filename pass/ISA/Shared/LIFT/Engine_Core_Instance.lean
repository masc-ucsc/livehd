/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: an ISA engine as a core engine (`IsaEngine.toEngineCore`)

Every Lean simulation engine maps into one core structure, `Sim.Engine_Core`
(`formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`): the RTL routes' engines
(`Compiler.Engine.toEngineCore`) and LIFT's ISA engines (here). The core is how a lockstep harness
(`Sim/Engine_Lockstep.lean`) or a theorem sees any engine one step at a time; what follows from its
contract is proved there once.

This module is apart from `Engine.lean` so that a driver that runs engines (`lift_run`) does not
import the core: its binary links the same code as before the core existed (one module more moved
the run loops' code addresses, and with them its speed, by a few percent).

Format and use: `pass/ISA/formats/isa_engine.md`, section 1 ("The core engine");
`sim/formats/engine-interfaces.md`.
-/
import LIFT.Engine
import LeanSemanticPrimitives.Sim.Engine_Core

namespace LIFT

/-! ## The engine as a core engine

Every Lean simulation engine maps into one core structure (`LeanSemanticPrimitives/Sim/Engine_Core.lean`), the
RTL routes' engines too (`Compiler.Engine.toEngineCore`). An ISA engine is a core engine one step at a time:
its start is an image and the address of the exit device; its step takes no input and gives no output: it is
`run s 1`, which either took the step (`fuel`: the budget of one is spent) or stopped (`done`, `unsupported`);
its counting step is `runStats s 1`; its log line is its commit line; its checkpoints are its own. The
reference's step is one step of its loop (`R.runN 1`). The run contract at `n = 1` gives the core's contract,
with exact stops (`IsaEngine.SoundWith.toEngineCore`, `IsaEngine.SoundWith.halts_as`). The fast `run` with a
budget, and what follows from its contract (`run_load`, `agree`), stay this structure's own: the core has no
run with a budget. -/

/-- One step as the core sees it, from `run s 1`: `fuel` means the step was taken. -/
def stepResultOf {σ : Type} : σ × Stop × Nat → Except (Stop × σ) (Unit × σ)
  | (s', .fuel, _) => .ok ((), s')
  | (s', st, _) => .error (st, s')

/-- The engine as a core engine (section header). -/
@[inline] def IsaEngine.toEngineCore {Ref σ : Type} (E : IsaEngine Ref σ) :
    Sim.Engine_Core (HDLProof.Run.Image × Option Nat) Unit Unit Stop Ref σ where
  name := E.name
  load x := E.load x.1 x.2
  step _ s := stepResultOf (E.run s 1)
  stepStats _ s :=
    let r := E.runStats s 1
    (stepResultOf r.1, r.2)
  view := E.view
  logLine := E.commitLine
  save? := E.save?
  restore? := E.restore?

/-- The reference as a core reference: its start, and one step of its loop. -/
def IsaRef.toEngineReference {Ref : Type} (R : IsaRef Ref) :
    Sim.Engine_Reference (HDLProof.Run.Image × Option Nat) Unit Unit Stop Ref where
  start x := R.start x.1 x.2
  step _ r :=
    match R.runN 1 r with
    | (r', .fuel, _) => .ok ((), r')
    | (_, st, _) => .error st

/-- One step of the reference's loop that stops leaves the state as it was. -/
theorem IsaRef.runN_one_stop {Ref : Type} (R : IsaRef Ref) {r r' : Ref} {st : Stop} {k : Nat}
    (h : R.runN 1 r = (r', st, k)) (hst : st ≠ .fuel) : r' = r := by
  simp only [IsaRef.runN, runByStep] at h
  split at h
  · cases h; rfl
  · split at h
    · cases h; exact absurd rfl hst
    · cases h; rfl

/-- **An engine with the contract is a core engine with the core's contract** against the reference as a
core reference. -/
theorem IsaEngine.SoundWith.toEngineCore {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref}
    {Inv : σ → Prop} (h : E.SoundWith R Inv) : E.toEngineCore.SoundWith R.toEngineReference Inv where
  load x := h.load x.1 x.2
  step s hs _ o s' hst := by
    obtain ⟨hinv, hrun⟩ := h.run s hs 1
    simp only [IsaEngine.toEngineCore] at hst ⊢
    simp only [IsaRef.toEngineReference]
    generalize E.run s 1 = r at hinv hrun hst
    obtain ⟨s1, st, k⟩ := r
    rw [← hrun]
    cases st with
    | fuel =>
      simp only [stepResultOf, Except.ok.injEq, Prod.mk.injEq] at hst
      obtain ⟨-, rfl⟩ := hst
      exact ⟨hinv, rfl⟩
    | done => simp [stepResultOf] at hst
    | unsupported => simp [stepResultOf] at hst
  stats _ s := by
    simp only [IsaEngine.toEngineCore]
    rw [h.stats s 1]
  ckpt sv rs hsv hrs s hs := h.ckpt sv rs hsv hrs s hs

/-- **An engine with the contract stops exactly as the reference does**, seen as a core engine: where it
stops, the reference stops for the same reason, and the state it hands back has the invariant and the
same view. -/
theorem IsaEngine.SoundWith.halts_as {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref}
    {Inv : σ → Prop} (h : E.SoundWith R Inv) : E.toEngineCore.Halts_As R.toEngineReference Inv where
  halt s hs _ st s' hst := by
    obtain ⟨hinv, hrun⟩ := h.run s hs 1
    simp only [IsaEngine.toEngineCore] at hst ⊢
    simp only [IsaRef.toEngineReference]
    generalize E.run s 1 = r at hinv hrun hst
    obtain ⟨s1, st1, k⟩ := r
    have hv := IsaRef.runN_one_stop R hrun.symm
    rw [← hrun]
    cases st1 with
    | fuel => simp [stepResultOf] at hst
    | done =>
      simp only [stepResultOf, Except.error.injEq, Prod.mk.injEq] at hst
      obtain ⟨rfl, rfl⟩ := hst
      exact ⟨hinv, hv (by decide), rfl⟩
    | unsupported =>
      simp only [stepResultOf, Except.error.injEq, Prod.mk.injEq] at hst
      obtain ⟨rfl, rfl⟩ := hst
      exact ⟨hinv, hv (by decide), rfl⟩

end LIFT
