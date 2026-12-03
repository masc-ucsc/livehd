/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`)

Every theorem of the route gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.

It also imports `Arch` (`LIFTRVSail/Arch/*.lean`) and the simulator `Fast` (`LIFTRVSail/Fast/*.lean`),
so `.build-proj.sh` builds them, and gates their entry points: `Arch`'s step, its driver step with
the clock, its decoder and its reset state, and `Fast`'s step, run loop and start state rest on no
axiom outside the three (no `sorry`, no native evaluation).
-/
import LIFTRVSail.Profile
import LIFTRVSail.Arch.Step
import LIFTRVSail.Fast.Step
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRVSail.rv32i_eq
#audit_axioms LIFTRVSail.Arch.try_step
#audit_axioms LIFTRVSail.Arch.driverStep
#audit_axioms LIFTRVSail.Arch.tick_clock
#audit_axioms LIFTRVSail.Arch.ext_decode
#audit_axioms LIFTRVSail.Arch.init
#audit_axioms LIFTRVSail.Fast.step
#audit_axioms LIFTRVSail.Fast.runN
#audit_axioms LIFTRVSail.Fast.loop
#audit_axioms LIFTRVSail.Fast.init
