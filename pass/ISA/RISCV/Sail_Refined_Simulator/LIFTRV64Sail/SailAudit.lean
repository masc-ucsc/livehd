/-
# The RV64 Sail model's entry points use only the standard axioms (LIFT G5c, stage 1)

Built by lake (`lake build LIFTRV64Sail.SailAudit`), not by `.build-proj.sh`: it imports the
generated model `LeanRV64IMAC` (Sail/model), which only lake builds. Each line fails the build on
any axiom beyond `propext`, `Classical.choice` and `Quot.sound` (`Projection/AxiomGate`): the
decoder, the instruction semantics, one step, Sail's top-level loop and its fuel loop
`loop.while_0`, the reservation of LR/SC (model state in this profile, intake patch
`patches/sail-riscv-rv64imac`), the oracle's entry and its start.
-/
import LeanRV64IMAC
import LIFTRV64Sail.Sail_Oracle.Main
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LeanRV64IMAC.Functions.encdec_backwards
#audit_axioms LeanRV64IMAC.Functions.ext_decode
#audit_axioms LeanRV64IMAC.Functions.execute
#audit_axioms LeanRV64IMAC.Functions.try_step
#audit_axioms LeanRV64IMAC.Functions.loop
#audit_axioms LeanRV64IMAC.Functions.loop.while_0
#audit_axioms LeanRV64IMAC.Functions.load_reservation
#audit_axioms LeanRV64IMAC.Functions.match_reservation
#audit_axioms LeanRV64IMAC.Functions.cancel_reservation
#audit_axioms LIFTRV64Sail.Sail_Oracle.run
#audit_axioms LIFTRV64Sail.Sail_Oracle.initMem
#audit_axioms LIFTRV64Sail.Sail_Oracle.startState
#audit_axioms LIFTRV64Sail.Sail_Oracle.startSeq
