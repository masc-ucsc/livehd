/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`)

Every theorem of the route gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.
-/
import LIFTRVSail.Profile
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRVSail.rv32i_eq
