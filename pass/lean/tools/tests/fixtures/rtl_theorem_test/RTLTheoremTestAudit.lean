/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of the RTL theorem's test instance (tests/rtl_theorem_test.sh)

`RTLTheoremTest.lean` is a test fixture, not part of LIFT: `rtl_theorem_test.sh` builds it and this
file. Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build
when a theorem depends on anything but `propext`, `Classical.choice`, `Quot.sound`.
-/
import RTLTheoremTest
import LeanSemanticPrimitives.Projection.AxiomGate

-- the engine's contract, the toy spec certificate's step evaluated in the kernel, the model's
-- refinement and environment, the start from the map's init, and `fast_rtl_streams` at the toy spec
#audit_axioms LIFT.RTLTheoremTest.ctrEngine_sound
#audit_axioms LIFT.RTLTheoremTest.ctr_interp
#audit_axioms LIFT.RTLTheoremTest.ctr_spec
#audit_axioms LIFT.RTLTheoremTest.ctr_refines
#audit_axioms LIFT.RTLTheoremTest.ctr_obeys
#audit_axioms LIFT.RTLTheoremTest.ctr_start
#audit_axioms LIFT.RTLTheoremTest.rtl_streams
