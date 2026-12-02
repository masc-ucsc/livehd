/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT's transaction-level specs (`pass/ISA/Transaction_Level_Simulator`)

Every theorem gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.
-/
import LIFTTxn.Spec
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTTxn.TxnSpec.run_append
