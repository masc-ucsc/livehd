/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 2 (`pass/ISA/RISCV/RTL_Derived_ILA_Simulator`)

Every theorem of the route proved in Lean gets an `#audit_axioms` line here (only `propext`,
`Classical.choice`, `Quot.sound`). SAT verdicts about a certificate are named F1 axioms and are
gated where they are instantiated, not here. A root of `.build-proj.sh`; nothing imports it.
-/
import LIFTRVIla.Expr
import LIFTRVIla.ISem
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRVIla.IExpr.eval_x_zero
-- the ILA's expressions as `ISem` expressions (`ISem.lean`): the embedding keeps the value
#audit_axioms LIFTRVIla.IExpr.toISem_eval
