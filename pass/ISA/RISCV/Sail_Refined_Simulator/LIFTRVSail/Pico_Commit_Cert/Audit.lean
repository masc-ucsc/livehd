/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of C_pico's proof (milestone M3c; lake side)

Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build when a
theorem depends on anything but `propext`, `Classical.choice`, `Quot.sound`. Built by lake, by name
(`lake build LIFTRVSail.Pico_Commit_Cert.Audit`), because the reifier and `CertBV` need Mathlib;
`pass/ISA/RISCV/Sail_Refined_Simulator/tests/commit_cert_test.sh` builds it.
-/
import LIFTRVSail.Pico_Commit_Cert.Refines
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
#audit_axioms LIFTRVSail.PicoCP.F.correct
-- the reified step on encoded states is the bit-vector model (`Step.lean`, generated)
#audit_axioms LIFTRVSail.PicoCP.env_ok
#audit_axioms LIFTRVSail.PicoCP.step_eq
-- the wires, decode-independent (`Wires.lean`, `Imm.lean`, `Datapath.lean`)
#audit_axioms LIFTRVSail.PicoCP.chain_getX
#audit_axioms LIFTRVSail.PicoCP.rs1v_eq
#audit_axioms LIFTRVSail.PicoCP.rs2v_eq
#audit_axioms LIFTRVSail.PicoCP.immI_eq
#audit_axioms LIFTRVSail.PicoCP.immS_eq
#audit_axioms LIFTRVSail.PicoCP.immB_eq
#audit_axioms LIFTRVSail.PicoCP.immU_eq
#audit_axioms LIFTRVSail.PicoCP.immJ_eq
#audit_axioms LIFTRVSail.PicoCP.aSRL_eq
#audit_axioms LIFTRVSail.PicoCP.aSLT_eq
#audit_axioms LIFTRVSail.PicoCP.taken_eq
#audit_axioms LIFTRVSail.PicoCP.mis_eq
#audit_axioms LIFTRVSail.PicoCP.strb_eq
#audit_axioms LIFTRVSail.PicoCP.lanes_eq
#audit_axioms LIFTRVSail.PicoCP.ldv_eq
-- the access and retirement wires are the profile's, by the decoder's cases (`Agree.lean`)
#audit_axioms LIFTRVSail.PicoCP.agreeW
#audit_axioms LIFTRVSail.PicoCP.wiresOK
-- the outputs and next state, phase by phase (`Out.lean`)
#audit_axioms LIFTRVSail.PicoCP.out_ok
#audit_axioms LIFTRVSail.PicoCP.out_words
#audit_axioms LIFTRVSail.PicoCP.next_fields
-- C_pico refines the commit spec (`Refines.lean`)
#audit_axioms LIFTRVSail.PicoCP.S_en
#audit_axioms LIFTRVSail.PicoCP.S_out
#audit_axioms LIFTRVSail.PicoCP.S_δ
#audit_axioms LIFTRVSail.PicoCP.oneToOne
#audit_axioms LIFTRVSail.PicoCP.oneToOneP
#audit_axioms LIFTRVSail.PicoCP.cert_eq_spec
