/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `block`: its run is `cached`'s, so `Fast_Engine`'s (milestone M5c), by instantiation

Kernel-only, gated in `LIFTRV32Sail/Audit.lean`. M5c's simulation is stated once for every instruction code
with the contract (`Block_Dispatch/Sound.lean`: `FetchOK`, `adv`, `irq_adv`, `execI_res`, `execBlock_sim`,
`loopB_eq`, `run_eq_cache`); here it is taken at the hand-written arms (`Instruction_Code.handContract`):

- `run_eq_cache`: **`Block_Engine.run m n = Cached_Engine.run m n` for every state**;
- `run_eq`: **`Block_Engine.run m n = Fast_Engine.run m n` under `Fast_Arch_Proof.Inv`**, with `Cached_Engine.run_eq`;
- `runStats_run`: the counting run is the run.
-/
import LIFTRV32Sail.Block_Engine.Step
import LIFTRV32Sail.Block_Dispatch.Sound
import LIFTRV32Sail.Cached_Engine.Sound

namespace LIFTRV32Sail.Block_Engine

open LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof LIFTRV32Sail.Instruction_Code

/-- **`block`'s run is `cached`'s run**, from every state. -/
theorem run_eq_cache (m : M) (n : Nat) : Block_Engine.run m n = Cached_Engine.run m n :=
  Block_Dispatch.run_eq_cache handContract m n

/-- **`block`'s run is `Fast_Engine`'s run**, from every state with `Fast_Engine`'s invariant (`Cached_Engine.run_eq`). -/
theorem run_eq (m : M) (h : Inv m) (n : Nat) : Block_Engine.run m n = Fast_Engine.run m n :=
  (run_eq_cache m n).trans (Cached_Engine.run_eq m h n)

/-- `Block_Engine.runStats` runs as `Block_Engine.run`. -/
theorem runStats_run (m : M) (n : Nat) :
    ((Block_Engine.runStats m n).1, (Block_Engine.runStats m n).2.1, (Block_Engine.runStats m n).2.2.1) =
      Block_Engine.run m n :=
  Block_Dispatch.runStats_run m n

end LIFTRV32Sail.Block_Engine
