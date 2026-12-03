/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`)

Every theorem of the route gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.

It also imports `Arch` (`LIFTRVSail/Arch/*.lean`), the simulator `Fast` (`LIFTRVSail/Fast/*.lean`)
and the proof that `Fast` refines `Arch` (`LIFTRVSail/Proof/*.lean`), so `.build-proj.sh` builds
them, and gates their entry points: `Arch`'s step, its driver step with the clock, its decoder and
its reset state, and `Fast`'s step, run loop and start state rest on no axiom outside the three (no
`sorry`, no native evaluation).
-/
import LIFTRVSail.Profile
import LIFTRVSail.Arch.Step
import LIFTRVSail.Fast.Step
import LIFTRVSail.Fast.Lockstep
import LIFTRVSail.Proof.ArchFast
import LIFTRVSail.Engine
import LIFTRVSail.EngineSound
import LIFTRVSail.EngineLockstep
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRVSail.rv32i_eq
#audit_axioms LIFTRVSail.Arch.try_step
#audit_axioms LIFTRVSail.Arch.driverStep
#audit_axioms LIFTRVSail.Arch.tick_clock
#audit_axioms LIFTRVSail.Arch.ext_decode
#audit_axioms LIFTRVSail.Arch.init
#audit_axioms LIFTRVSail.Fast.step
#audit_axioms LIFTRVSail.Fast.runN
#audit_axioms LIFTRVSail.Fast.loop
#audit_axioms LIFTRVSail.Fast.init
#audit_axioms LIFTRVSail.FastLockstep.stepK_map
-- `Fast` refines `Arch` (milestone M2.3, `Proof/ArchFast.lean`)
#audit_axioms LIFTRVSail.Fast.step_view
#audit_axioms LIFTRVSail.Fast.runN_view
#audit_axioms LIFTRVSail.Fast.loop_eq_runN
#audit_axioms LIFTRVSail.Fast.run_init
#audit_axioms LIFTRVSail.Fast.init_inv
#audit_axioms LIFTRVSail.Fast.view_init
#audit_axioms LIFTRVSail.Proof.stepF_spec
#audit_axioms LIFTRVSail.Proof.slowF_spec
#audit_axioms LIFTRVSail.Proof.driverStep_frame
#audit_axioms LIFTRVSail.Proof.view_ofArch
#audit_axioms LIFTRVSail.Proof.decode_spec
-- the engines (milestone M2.5, `Engine.lean`, `EngineSound.lean`): each one's contract, in M2.3's form,
-- and the selector's
#audit_axioms LIFTRVSail.archRef_runN
#audit_axioms LIFTRVSail.Fast.runN_eq_runByStep
#audit_axioms LIFTRVSail.Fast.loopStats_loop
#audit_axioms LIFTRVSail.Fast.runStats_run
#audit_axioms LIFTRVSail.fastEngine_run
#audit_axioms LIFTRVSail.fastEngine_sound
#audit_axioms LIFTRVSail.fastEngine_run_view
#audit_axioms LIFTRVSail.fastEngine_load_inv
#audit_axioms LIFTRVSail.compactX_eq
#audit_axioms LIFTRVSail.archStep_eq
#audit_axioms LIFTRVSail.archEngine_sound
#audit_axioms LIFTRVSail.archEngine_run_view
#audit_axioms LIFTRVSail.selectEngine_sound
#audit_axioms LIFTRVSail.selectEngine_run
#audit_axioms LIFTRVSail.fastEngine
#audit_axioms LIFTRVSail.archEngine
