/-
# One lockstep harness for every engine (`Sim.lockstepLoop`, `Sim.lockstepCompare`)

A lockstep harness runs two engines side by side on the same inputs and compares them after every
step, so the first step where they part is reported, with what differs. LiveHD has one for every
kind of engine (`Sim.Engine_Core`, `Sim/Engine_Core.lean`), written once here:
- `lockstepCompare C i c r₁ r₂`: step `i`'s two results compared: when both engines stepped,
  `C.stepped` compares them and gives the states to go on from and the carried value (or the
  report of a difference); when either stopped, `C.stopped` gives the report;
- `lockstepLoop E₁ E₂ C inputs finish fuel i s₁ s₂ c`: at most `fuel` steps from step `i`: each
  step is `E₁.stepStats` and `E₂.step` on input `inputs i`, then `lockstepCompare`; when the
  budget runs out, `finish`.

An instance gives the checker (`Lockstep_Checker`): what to compare and how to report. `Carry` is
what it keeps from one step to the next, as plain values (what the report of the next step needs,
taken from a state before it; counts; the addresses a run wrote). The engines' states go from one
step to the next as arguments, and the checker receives the states after a step, never the states
before it: no state is held across a step, so an engine that updates its state in place (LIFT's
`fast` pages) still does.

The instances:
- LIFT route 1's `EngineLockstep.run` (any two ISA engines, `IsaEngine.toEngineCore`), and through
  it `Fast_Engine/Lockstep.lean` (`fast` against `arch`): `lockstepLoop`;
- the Sail oracle's `lift_lockstep` (`Sail_Oracle/Lockstep.lean`, Sail's model against
  `RV32_Arch_Model`, each as a core engine): `lockstepLoop`;
- `cert_run lockstep:<route>` (`pass/lean/tools/sim/cert_run.lean`): its run steps the design itself
  (a closed loop with a host), so it uses `lockstepCompare` on the run's applied step and the
  lockstep engine's step (`Compiler.Engine.toEngineCore`) on the same tick.

What a harness checks is what `Sim.Engine_Core.step_agree` proves of two engines with the
contract and exact stops: from states that view the same, the same step.

Mathlib-free.
-/
import LeanSemanticPrimitives.Sim.Engine_Core

namespace Sim

/-- An instance's part of a lockstep run of two engines (module header): how step `i`'s results
are compared, from the value `Carry` kept since the step before. -/
structure Lockstep_Checker (Output₁ Halt₁ σ₁ Output₂ Halt₂ σ₂ Carry Report : Type) where
  /-- both engines stepped: the states to go on from (a control may change one) and the value to
  carry, or the report of a difference -/
  stepped : Nat → Carry → Output₁ → σ₁ → Engine_Counters → Output₂ → σ₂ → Except Report (σ₁ × σ₂ × Carry)
  /-- one engine stopped, or both: the report (both stopped alike may be the run's end) -/
  stopped : Nat → Carry → Except (Halt₁ × σ₁) (Output₁ × σ₁) → Except (Halt₂ × σ₂) (Output₂ × σ₂) → Report

/-- Step `i`'s two results compared by the checker (module header). -/
@[inline] def lockstepCompare {Output₁ Halt₁ σ₁ Output₂ Halt₂ σ₂ Carry Report : Type}
    (C : Lockstep_Checker Output₁ Halt₁ σ₁ Output₂ Halt₂ σ₂ Carry Report) (i : Nat) (c : Carry)
    (r₁ : Except (Halt₁ × σ₁) (Output₁ × σ₁) × Engine_Counters) (r₂ : Except (Halt₂ × σ₂) (Output₂ × σ₂)) :
    Except Report (σ₁ × σ₂ × Carry) :=
  let (a, k) := r₁
  match a, r₂ with
  | .ok (o₁, s₁), .ok (o₂, s₂) => C.stepped i c o₁ s₁ k o₂ s₂
  | a, b => .error (C.stopped i c a b)

/-- **The lockstep loop** (module header): at most `fuel` more steps, from step `i`. -/
def lockstepLoop {Start₁ Start₂ Input Output₁ Output₂ Halt₁ Halt₂ View₁ View₂ σ₁ σ₂ Carry Report : Type}
    (E₁ : Engine_Core Start₁ Input Output₁ Halt₁ View₁ σ₁) (E₂ : Engine_Core Start₂ Input Output₂ Halt₂ View₂ σ₂)
    (C : Lockstep_Checker Output₁ Halt₁ σ₁ Output₂ Halt₂ σ₂ Carry Report) (inputs : Nat → Input)
    (finish : Nat → Carry → σ₁ → σ₂ → Report) : Nat → Nat → σ₁ → σ₂ → Carry → Report
  | 0, i, s₁, s₂, c => finish i c s₁ s₂
  | fuel + 1, i, s₁, s₂, c =>
    let x := inputs i
    match lockstepCompare C i c (E₁.stepStats x s₁) (E₂.step x s₂) with
    | .ok (s₁', s₂', c') => lockstepLoop E₁ E₂ C inputs finish fuel (i + 1) s₁' s₂' c'
    | .error rep => rep

end Sim
