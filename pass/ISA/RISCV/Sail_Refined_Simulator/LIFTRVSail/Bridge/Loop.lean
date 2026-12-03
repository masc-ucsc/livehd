/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: Sail's top-level loop with fuel

Sail's `loop` (`Sail/model/LeanRV32IMC/Step.lean`) is a `while` over the loop variables `(i,
step_no)`; Lean compiles it with `Loop.forIn`, which the kernel cannot unfold. `loopBody` is the
`while`'s body, copied from the generated `loop` text (the same `do` block, the same names), and
`sailRunN n` runs at most `n` iterations: each checks `htif_done` first, as the `while` does.
`loop` itself is `sailRunN` with unbounded fuel from `(0, 0)`, run until `htif_done`.
-/
import LeanRV32IMC

namespace LIFTRVSail.Bridge

open Sail LeanRV32IMC.Functions
open Register

/-- One iteration of the `while` in Sail's `loop`, on its loop variables `(i, step_no)`
(copied from the generated `loop`). -/
def loopBody (loop_vars : Nat × Nat) : SailM (Nat × Nat) := do
  let (i, step_no) := loop_vars
  let stepped ← do (try_step step_no true)
  let step_no ← (( do
    if (stepped : Bool)
    then
      (do
        let step_no : Nat := (step_no +i 1)
        let _ : Unit :=
          if ((get_config_print_instr ()) : Bool)
          then (print_step ())
          else ()
        (cycle_count ())
        (pure step_no))
    else (pure step_no) ) : SailM Nat )
  let i ← (( do
    if ((← Sail.readReg htif_done) : Bool)
    then
      (do
        let exit_val ← do (pure (BitVec.toNatInt (← Sail.readReg htif_exit_code)))
        let _ : Unit :=
          if ((exit_val == 0) : Bool)
          then (print "SUCCESS")
          else (print_int "FAILURE: " exit_val)
        (pure i))
    else
      (do
        let i : Nat := (i +i 1)
        if ((i == plat_insns_per_tick) : Bool)
        then
          (do
            (tick_clock ())
            (pure 0))
        else (pure i)) ) : SailM Nat )
  (pure (i, step_no))

/-- At most `n` iterations of Sail's `loop` from the loop variables `iv`: each checks
`htif_done` first, as the `while` does. -/
def sailRunN : Nat → Nat × Nat → SailM (Nat × Nat)
  | 0, iv => pure iv
  | n + 1, iv => do
    if (← (λ (_i, _step_no) => do (pure (LeanRV32IMC.Functions.not (← Sail.readReg htif_done)))) iv) then sailRunN n (← loopBody iv)
    else pure iv

end LIFTRVSail.Bridge
