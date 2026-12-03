/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`)

Every theorem of the route gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.

It also imports `Arch` (`LIFTRVSail/Arch/*.lean`), so `.build-proj.sh` builds it, and gates its
entry points: the step, the driver step with the clock, the decoder and the reset state rest on no
axiom outside the three (no `sorry`, no native evaluation).
-/
import LIFTRVSail.Profile
import LIFTRVSail.Arch.Step
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRVSail.rv32i_eq
#audit_axioms LIFTRVSail.Arch.try_step
#audit_axioms LIFTRVSail.Arch.driverStep
#audit_axioms LIFTRVSail.Arch.tick_clock
#audit_axioms LIFTRVSail.Arch.ext_decode
#audit_axioms LIFTRVSail.Arch.init
