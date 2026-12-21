/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `cached`: `Fast_Engine` with a decode cache (milestone M5b), the cache dispatch's hand instance

Since G4 the decode cache is one dispatch for every instruction code (`Cache_Dispatch/Step.lean`: the cache,
its fills and drops, the step and the loops, all taking the code knob). The engine `cached` is that
dispatch over `Fast_Engine`'s hand-written arms: `Cached_Engine.run` and `Cached_Engine.runStats` are
`Cache_Dispatch.run .hand` and `Cache_Dispatch.runStats .hand`, compiled for the hand code alone (the
dispatch's loops are `@[specialize code]`). The proof that `run` is `Fast_Engine.run`:
`Cached_Engine/Sound.lean`, from `Cache_Dispatch/Sound.lean`.
-/
import LIFTRV32Sail.Cache_Dispatch.Step

namespace LIFTRV32Sail.Cached_Engine

open LIFTRV32Sail.Fast_Engine

/-- At most `n` steps from `m`, with an empty decode cache: the cache dispatch over the hand-written
arms. -/
@[noinline] def run (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  Cache_Dispatch.run .hand m n

/-- `run`, counting the steps of the slow path. -/
@[noinline] def runStats (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  Cache_Dispatch.runStats .hand m n

end LIFTRV32Sail.Cached_Engine
