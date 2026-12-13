/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of C_toy's translation validation and bit-vector model (lake side)

C_toy (`toy_cp.py`) goes through the same generated proof as a core profile's commit-level
certificate: the reifier's translation validation (`TV.lean`), then certgen's bit-vector model
(`Nodes.lean`, `Bind.lean`, `Step.lean`) on top of `LIFT/CertBV.lean`. It is LiveHD's self-test of that
scheme. Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build
when a theorem depends on anything but `propext`, `Classical.choice`, `Quot.sound`. Built by lake, by name
(`lake build LIFT.CommitToyCert.Audit`), because the reifier and `CertBV` need Mathlib;
`pass/ISA/RISCV/Sail_Refined_Simulator/tests/commit_cert_test.sh` builds it.
-/
import LIFT.CommitToyCert.Step
import LeanSemanticPrimitives.Projection.AxiomGate

-- the generic base of a certificate's bit-vector model (`LIFT/CertBV.lean`)
#audit_axioms LIFT.CertBV.ag_run
#audit_axioms LIFT.CertBV.ag_src
#audit_axioms LIFT.CertBV.ag_pre
#audit_axioms LIFT.CertBV.bind_and
#audit_axioms LIFT.CertBV.bind_or
#audit_axioms LIFT.CertBV.bind_mux
#audit_axioms LIFT.CertBV.bind_getmask
-- translation validation: the reified step is `interpretDesign`'s (`TV.lean`)
#audit_axioms LIFT.CommitToyCP.F.correct
-- the reified step on encoded states is the bit-vector model (`Step.lean`, generated)
#audit_axioms LIFT.CommitToyCP.srcs_ok
#audit_axioms LIFT.CommitToyCP.env_ok
#audit_axioms LIFT.CommitToyCP.step_eq
