/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the `pico` profile's commit records from `Arch_Model`'s run (milestone M3c)

`commits_arch`: on a run in the pico class (`Pico.PicoRun`, R1-L6), the commit records of `n + 1` steps
of the `pico` reference (`PicoCommit.commits`), each as its pc, word and trap (`PicoCommit.pit`), are
the retirement entries of `Arch_Model`'s record of its first `n` steps on the pico platform
(`Pico.archRecord`, `Pico_Arch.lean`). From `PicoCommit.commits_cross` (the commit level and the bus
level retire the same instructions) and `Pico.trace_eq` (the bus-level record is `Arch_Model`'s).
Apart from `Pico_Commit.lean`, so that C_pico's proof does not import `Arch_Model`. Mathlib-free,
kernel-only.
-/
import LIFTRVSail.Pico_Commit
import LIFTRVSail.Pico_Arch_Proof

namespace LIFTRVSail.PicoCommit

open LIFT LIFT.Commit LIFTRVSail.Pico

/-- **The commit records come from `Arch_Model`'s run** (on a run in the pico class). -/
theorem commits_arch (img : HDLProof.Run.Image) (n : Nat) (h : PicoRun n (archStart img, 0)) :
    (commits img (n + 1)).map pit = (archRecord n (archStart img, 0)).filterMap commitOf := by
  rw [commits_cross, trace_eq img n h]
  simp [List.filterMap_cons, resetTx, fetchTx, commitOf]

end LIFTRVSail.PicoCommit
