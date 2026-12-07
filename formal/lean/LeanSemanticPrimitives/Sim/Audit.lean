/-
# The axiom gate of the Lean simulation engines' shared modules (`LeanSemanticPrimitives/Sim`)

Each line is `#audit_axioms` (`Projection.AxiomGate`): it fails the build on any axiom outside
`propext`, `Classical.choice`, `Quot.sound`. The gate lives here, not beside the theorems, so the
shared modules import nothing (an engine that maps into `Sim.Engine_Core` keeps its import closure
free of Lean's own modules). A root of `.build-proj.sh`; nothing imports it.
-/
import LeanSemanticPrimitives.Sim.Engine_Core
import LeanSemanticPrimitives.Sim.Engine_Lockstep
import LeanSemanticPrimitives.Projection.AxiomGate

-- the core engine's contract, stated once (`Engine_Core.lean`): runs, exact stops, two engines
#audit_axioms Sim.Engine_Core.trace_inv
#audit_axioms Sim.Engine_Core.SoundWith.trace_load
#audit_axioms Sim.Engine_Core.trace_halts
#audit_axioms Sim.Engine_Core.trace_exact
#audit_axioms Sim.Engine_Core.stepView_eq
#audit_axioms Sim.Engine_Core.step_agree
#audit_axioms Sim.Engine_Core.SoundWith.agree
#audit_axioms Sim.Engine_Core.trace_agree_exact
