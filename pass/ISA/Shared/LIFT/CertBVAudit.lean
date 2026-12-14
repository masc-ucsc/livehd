/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of the base of a certificate's bit-vector model (lake side)

`LIFT/CertBV.lean` holds the lemmas that certgen's generated proofs use (`commit_cert/certgen.py`,
`Circ.lean_model_files`): a certificate's reified step read as bit vectors. Each line is
`#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build when a theorem
depends on anything but `propext`, `Classical.choice`, `Quot.sound`. Built by lake, by name
(`lake build LIFT.CertBVAudit`), because `CertBV` needs Mathlib (the reifier);
`pass/ISA/RISCV/Sail_Refined_Simulator/tests/commit_cert_test.sh` builds it.
-/
import LIFT.CertBV
import LeanSemanticPrimitives.Projection.AxiomGate

-- the generic base of a certificate's bit-vector model (`LIFT/CertBV.lean`)
#audit_axioms LIFT.CertBV.ag_run
#audit_axioms LIFT.CertBV.ag_src
#audit_axioms LIFT.CertBV.ag_pre
#audit_axioms LIFT.CertBV.bind_and
#audit_axioms LIFT.CertBV.bind_or
#audit_axioms LIFT.CertBV.bind_mux
#audit_axioms LIFT.CertBV.bind_getmask
