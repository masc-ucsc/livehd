/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# `Fast_Engine` against `RV32_Arch_Model`, step by step

The harness of `fast_lockstep` (`tests/fast_lockstep.lean`): route 1's lockstep harness
(`EngineLockstep.lean`, written once over the engine interface) on the engines `fast` and `arch`
(`Engine.lean`). It runs `Fast_Engine` and `RV32_Arch_Model` side by side on one program, as `lift_lockstep` runs
`RV32_Arch_Model` and Sail (`Sail_Oracle/Lockstep.lean`), with no Sail.

Start: each engine's `load` (`Fast_Engine.load`: the program's pages, `Fast_Engine.init`; `arch`: `RV32_Arch_Model.init` on
pages of its own). Steps: `Fast_Engine.run` and `RV32_Arch_Model.driverStep` (which includes the clock), one at a
time. It stops when HTIF says done, at `max` steps, or at the first difference.

Compared after every step (and after the start), `view` of `Fast_Engine`'s state against `RV32_Arch_Model`'s:
- pc and nextPC, the 32 stored registers (x0 included: `RV32_Arch_Model` keeps it, `Fast_Engine` keeps it in entry
  32), the privilege;
- every CSR, `minstret_increment`, the HTIF state, and the driver's tick count;
- the bytes the step can write (the bytes of the instruction's store, `Fast_Engine.footprint`).
At the end, every byte of every store, and every byte of the image and of the first 64 KiB of RAM
that `Fast_Engine` changed from its start value (reading `RV32_Arch_Model`'s memory, a chain of closures, at every
address would dominate the run; a store `Fast_Engine` missed is caught at its step).

A run also counts the steps `Fast_Engine` took on its fast path (the `fast` engine's first counter).
-/
import HDLProof.Run.Image
import LIFTRV32Sail.EngineLockstep

namespace LIFTRV32Sail.FastLockstep

open LIFTRV32Sail.Fast_Engine LIFTRV

/-- One step of `Fast_Engine`, and whether it took the fast path. -/
def stepK (m : M) : Option (M × Bool) :=
  match stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k =>
    some (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, true)
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
    some (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, false)
  | .stop .. => none

/-- `step` with the fast/slow flag dropped is `Fast_Engine.step`. -/
theorem stepK_map (m : M) : (stepK m).map Prod.fst = step m := by
  unfold stepK step
  cases stepF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k <;> rfl

/-- How a lockstep run ended. -/
structure Outcome where
  status   : String          -- SAME, DIFF, UNSUPPORTED
  line     : String
  details  : Array String := #[]
  verdict  : String := ""
  steps    : Nat := 0
  fast     : Nat := 0

/-- `Fast_Engine` and `RV32_Arch_Model` in lockstep on an image, with HTIF at `tohost` when given, for at most
`maxSteps` steps (`EngineLockstep.runImage` on `fast` and `arch`). `perturb` changes `Fast_Engine`'s
state after the given step (the harness's control). -/
def runImage (name : String) (img : HDLProof.Run.Image) (tohost : Option Nat) (maxSteps : Nat)
    (perturb : Option (Nat × (M → M)) := none) : IO Outcome := do
  let o ← EngineLockstep.runImage fastEngine archEngine name img tohost maxSteps perturb
  pure { status := o.status, line := o.line, details := o.details, verdict := o.verdict, steps := o.steps,
         fast := o.count "fast" }

end LIFTRV32Sail.FastLockstep
