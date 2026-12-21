/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the step dispatch (fetch and decode every step)

RV32's `Step_Dispatch/Step.lean` at RV64. The dispatch with no cache: each step is the code's step
(`Instruction_Code.stepOf code`: `Fast_Engine`'s guards, translation of the pc, fetch and the code's decoder, the
code's instruction, `Fast_Engine`'s end of a step, else the slow path), and the loop is `Fast_Engine.loop`'s, with
HTIF's `done` tested before every step. For the hand code this loop is `Fast_Engine.loop` itself, for the generated
code `Generated_Engine.genLoop` (`Step_Dispatch/Sound.lean`: `loop_hand`, `loop_generated`): the engines `fast` and
`generated` are the step dispatch's two instances, and run their own compiled loops. The cache's and the block's
proofs end here (`Cache_Dispatch.run_eq`: the cache's run is this run). RV64's driver step is total, so a step
always has a next state and a run never stops as `unsupported`.
-/
import LIFTRV64Sail.Instruction_Code.Code_Knob

namespace LIFTRV64Sail.Step_Dispatch

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Instruction_Code

/-- A code's step on the record (always `some`: RV64's driver step is total; an `Option` for LIFT's `runByStep`). -/
def step (code : CodeKnob) (m : M) : Option M :=
  match stepOf code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k with
  | .next pc x pages minstret mcycle mtime mip minc cnt k => some ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩
  | .nextS pc x pages minstret mcycle mtime mip minc cnt k => some ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩

/-- At most `n` steps of a code on the state's fields (`Fast_Engine.loop` with `stepOf code`). -/
@[specialize code] def loop (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match stepOf code pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loop code pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k => loop code pc x pages minstret mcycle mtime mip minc cnt k n

/-- `loop` from a record. -/
@[inline] def run (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  loop code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

end LIFTRV64Sail.Step_Dispatch
