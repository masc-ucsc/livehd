/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `cached`: its run is `Fast_Engine`'s (milestone M5b), by instantiation

Kernel-only, gated in `LIFTRVSail/Audit.lean`. M5b's simulation is stated once for every instruction code
with the contract (`Cache_Dispatch/Sound.lean`: `CacheOK`, `stepC_sim`, `stepC_ok`, `loopC_eq`, `run_eq`);
here it is taken at the hand-written arms (`Instruction_Code.handContract`):

- `run_eq`: **`Cached_Engine.run m n = Fast_Engine.run m n` for every state with `Fast_Arch_Proof.Inv`**: the
  cache dispatch's run is the step dispatch's (`Cache_Dispatch.run_eq`), which for the hand code is
  `Fast_Engine.run` (`Step_Dispatch.run_hand`);
- `runStats_run`: the counting run is the run;
- `stepF_next_k`, `stepF_next_done`: a step of `Fast_Engine` on the fast path leaves `k`, so HTIF's `done`,
  unchanged (`Step_Dispatch.stepOf_next_k` at the hand code), why `cached` tests `done` only after slow
  steps.
-/
import LIFTRVSail.Cached_Engine.Step
import LIFTRVSail.Cache_Dispatch.Sound

namespace LIFTRVSail.Cached_Engine

open LIFTRVSail.Fast_Engine LIFTRVSail.Fast_Arch_Proof LIFTRVSail.Instruction_Code

/-- **`cached`'s run is `Fast_Engine`'s run**, from every state with `Fast_Engine`'s invariant. -/
theorem run_eq (m : M) (h : Inv m) (n : Nat) : Cached_Engine.run m n = Fast_Engine.run m n :=
  (Cache_Dispatch.run_eq handContract m h n).trans (Step_Dispatch.run_hand m n)

/-- `Cached_Engine.runStats` runs as `Cached_Engine.run`. -/
theorem runStats_run (m : M) (n : Nat) :
    ((Cached_Engine.runStats m n).1, (Cached_Engine.runStats m n).2.1, (Cached_Engine.runStats m n).2.2.1) =
      Cached_Engine.run m n :=
  Cache_Dispatch.runStats_run m n

/-- **A step of `Fast_Engine` on the fast path leaves `k` unchanged.** -/
theorem stepF_next_k {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : stepF pc x pages minstret mcycle mtime mip minc cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k :=
  Step_Dispatch.stepOf_next_k handContract (by rw [stepOf_hand]; exact h)

/-- **So a fast step cannot change HTIF's `done`**: testing it only after slow steps loses nothing. -/
theorem stepF_next_done {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : stepF pc x pages minstret mcycle mtime mip minc cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k'.htif.done = k.htif.done := by
  rw [stepF_next_k h]

end LIFTRVSail.Cached_Engine
