/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT's ISA-independent modules (`pass/ISA/Shared`)

Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build on
any axiom outside `propext`, `Classical.choice`, `Quot.sound`. A root of `.build-proj.sh`; nothing
imports it.
-/
import LIFT.Mem
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFT.Mem.write_same
#audit_axioms LIFT.Mem.write_other
