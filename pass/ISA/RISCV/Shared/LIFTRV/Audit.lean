/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT's RISC-V shared modules (`pass/ISA/RISCV/Shared`)

Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build on
any axiom outside `propext`, `Classical.choice`, `Quot.sound`. LIFT's own theorems are kernel-only
(`pass/ISA/README.md`). A root of `.build-proj.sh`; nothing imports it.
-/
import LIFTRV.Arch
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRV.State.readX_zero
#audit_axioms LIFTRV.State.readX_writeX
