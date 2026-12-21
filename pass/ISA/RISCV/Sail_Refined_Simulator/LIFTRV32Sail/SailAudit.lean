/-
# The Sail model's entry points use only the standard axioms

Built by lake (`lake build LIFTRV32Sail.SailAudit`), not by `.build-proj.sh`: it imports the
generated model `LeanRV32IMC` (Sail/model), which only lake builds. Each line fails the build on
any axiom beyond `propext`, `Classical.choice` and `Quot.sound` (`Projection/AxiomGate`): the
decoder, the instruction semantics, one step, Sail's top-level loop and its fuel loop
`loop.while_0` (Sail's `while`, emitted total by the backend patch 0002), the oracle's entry, and
its start (`Sail_Oracle/Start.lean`: the start memory, the start state, the start sequence, and their
forms for another platform: the fill from any base, the start sequence on a platform given by the caller).
-/
import LeanRV32IMC
import LIFTRV32Sail.Sail_Oracle.Main
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LeanRV32IMC.Functions.encdec_backwards
#audit_axioms LeanRV32IMC.Functions.ext_decode
#audit_axioms LeanRV32IMC.Functions.execute
#audit_axioms LeanRV32IMC.Functions.try_step
#audit_axioms LeanRV32IMC.Functions.loop
#audit_axioms LeanRV32IMC.Functions.loop.while_0
#audit_axioms LIFTRV32Sail.Sail_Oracle.run
#audit_axioms LIFTRV32Sail.Sail_Oracle.initMem
#audit_axioms LIFTRV32Sail.Sail_Oracle.startState
#audit_axioms LIFTRV32Sail.Sail_Oracle.startSeq
#audit_axioms LIFTRV32Sail.Sail_Oracle.initMemAt
#audit_axioms LIFTRV32Sail.Sail_Oracle.startStateAt
#audit_axioms LIFTRV32Sail.Sail_Oracle.startSeqOn
