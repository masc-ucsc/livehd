/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `block`: basic blocks over `cached`'s decode cache (milestone M5c), the block dispatch's hand instance

Since G4 the basic blocks are one dispatch for every instruction code (`Block_Dispatch/Step.lean`: runs of
blocks over the cache dispatch's decode cache, the interrupt budget, the counters at once, then one step
of the cache dispatch, all taking the code knob). The engine `block` is that dispatch over `Fast_Engine`'s
hand-written arms: `Block_Engine.run` and `Block_Engine.runStats` are `Block_Dispatch.run .hand` and
`Block_Dispatch.runStats .hand`, compiled for the hand code alone. The proof that `run` is `Cached_Engine.run`,
so `Fast_Engine.run`: `Block_Engine/Sound.lean`, from `Block_Dispatch/Sound.lean`.
-/
import LIFTRV32Sail.Block_Dispatch.Step

namespace LIFTRV32Sail.Block_Engine

open LIFTRV32Sail.Fast_Engine

/-- At most `n` steps from `m`, with an empty decode cache: the block dispatch over the hand-written
arms. -/
@[noinline] def run (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  Block_Dispatch.run .hand m n

/-- `run`, counting the steps of the slow path. -/
@[noinline] def runStats (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat × Nat :=
  Block_Dispatch.runStats .hand m n

end LIFTRV32Sail.Block_Engine
